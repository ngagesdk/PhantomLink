#!/usr/bin/env python3
"""Real socket, restart, isolation, and compare-and-swap tests for save sync."""
import base64
import concurrent.futures
import hashlib
import http.client
import io
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import zipfile
import zlib
from pathlib import Path

SERVER = os.path.abspath(sys.argv[1])
ROOT = Path.cwd() / "sync-test-data"
ROUTE = "/v1/phantom-kingdom/save"
LIMIT = 1024 * 1024


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def authorization(user, password="pw"):
    return "Basic " + base64.b64encode((user + ":" + password).encode()).decode()


def request(p, method="GET", user="Alice", password="pw", body=None, headers=None, path=ROUTE):
    h = {"Authorization": authorization(user, password)}
    h.update(headers or {})
    conn = http.client.HTTPConnection("127.0.0.1", p, timeout=20)
    conn.request(method, path, body=body, headers=h)
    r = conn.getresponse()
    result = (r.status, dict(r.getheaders()), r.read())
    conn.close()
    return result


def raw(p, data):
    with socket.create_connection(("127.0.0.1", p), timeout=10) as sock:
        sock.settimeout(10)
        sock.sendall(data)
        response = b""
        while True:
            part = sock.recv(65536)
            if not part:
                break
            response += part
        return int(response.split(b" ", 2)[1])


def start(p, bridge, accounts, directory, extra=()):
    args = [SERVER, "--port=" + str(bridge), "--discovery=0", "--status_interval=0",
            "--arena_accounts=" + str(accounts), "--sync_dir=" + str(directory), "--sync_port=" + str(p)]
    args.extend(extra)
    proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        if proc.poll() is not None:
            raise AssertionError("server exited during startup: " + str(proc.returncode))
        try:
            with socket.create_connection(("127.0.0.1", p), timeout=.1):
                return proc
        except OSError:
            time.sleep(.05)
    proc.terminate()
    proc.wait(timeout=10)
    raise AssertionError("server did not start")


def stop(proc):
    proc.terminate()
    proc.wait(timeout=10)
    assert proc.returncode == 0, proc.returncode


def utf16_name(text, size):
    return (text.encode("utf-16-le") + b"\x1b\0").ljust(size, b"\0")


def save_archive(vp, loot, area, top_type, compression):
    save = bytearray(0x2958)
    save[7] = area
    save[9:12] = vp.to_bytes(3, "big")
    save[12:15] = loot.to_bytes(3, "big")
    for slot in range(50):
        save[0x34 + slot * 0x20] = 0xff
    save[0x34], save[0x34 + 14] = 1, 5
    for slot, (kind, item, rank) in enumerate(((5, 1, 2), (6, 0, 7), (7, 2, 7), (5, 0, 1))):
        save[0x1694 + slot * 16:0x1694 + slot * 16 + 6] = bytes((kind, item, 0, 0, 0, rank))
    save[0x34 + 0x20], save[0x34 + 0x20 + 14] = top_type, 9
    save[-4:] = zlib.crc32(save[:-4]).to_bytes(4, "little")
    archive = io.BytesIO()
    with zipfile.ZipFile(archive, "w", compression=compression) as z:
        z.writestr("save.dat", save)
        z.writestr("identity.cfg", "imei=000000000000000\n")
    return archive.getvalue()


def main():
    ROOT.mkdir()  # Never overwrite an existing directory.
    proc = None
    try:
        directory = ROOT / "archives"
        directory.mkdir()
        accounts = ROOT / "accounts.txt"
        digest = hashlib.sha1(b"pw").hexdigest()
        accounts.write_text("".join(f"{user}\tpwsha1\t{digest}\n{user}\timei\t{imei}\n"
                                    for user, imei in (("Alice", "111"), ("Bob", "222"), ("../victim", "333"))))
        original_accounts = accounts.read_bytes()
        p, bridge = port(), port()
        while bridge == p:
            bridge = port()
        missing = subprocess.run([SERVER, "--port=" + str(bridge), "--discovery=0",
                                  "--arena_accounts=" + str(ROOT / "missing"),
                                  "--sync_dir=" + str(directory), "--sync_port=" + str(p)],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        assert missing.returncode != 0
        proc = start(p, bridge, accounts, directory)
        result = request(p, user="Nobody")
        assert result[0] == 401, result
        assert request(p, password="bad")[0] == 401
        assert request(p)[0] == 404
        assert request(p, "PUT", body=b"one")[0] == 428
        status, headers, _ = request(p, "PUT", body=b"\0first\xff", headers={"If-None-Match": "*"})
        assert status == 201 and headers["ETag"] == '"1"', (status, headers)
        assert request(p, user="Bob")[0] == 404
        assert request(p, user="ALICE")[2] == b"\0first\xff"
        assert request(p, "PUT", body=b"x", headers={"If-None-Match": "*"})[0] == 412
        assert request(p, "PUT", body=b"x", headers={"If-Match": '"2"'})[0] == 412
        assert request(p, "PUT", user="Bob", body=b"b", headers={"If-Match": '"1"'})[0] == 412
        assert request(p, "PUT", user="../victim", body=b"unsafe-name", headers={"If-None-Match": "*"})[0] == 201
        assert not (ROOT / "victim").exists()
        assert request(p, user="../victim")[2] == b"unsafe-name"
        assert request(p, "PUT", body=b"x", headers={"If-Match": 'W/"1"'})[0] == 400
        assert request(p, "PUT", body=b"x", headers={"If-Match": '"1"', "If-None-Match": "*"})[0] == 400
        auth = authorization("Alice").encode()
        prefix = b"PUT " + ROUTE.encode() + b" HTTP/1.1\r\nAuthorization: " + auth + b"\r\n"
        assert raw(p, prefix + b"If-Match: \"1\"\r\n\r\n") == 411
        assert raw(p, prefix + b"Content-Length: 1\r\nContent-Length: 1\r\nIf-Match: \"1\"\r\n\r\nx") == 400
        assert raw(p, prefix + b"Transfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n") == 400
        assert raw(p, prefix + b"Content-Length: 1048577\r\nIf-Match: \"1\"\r\n\r\n") == 413
        with socket.create_connection(("127.0.0.1", p), timeout=10) as sock:
            sock.sendall(prefix + b"Content-Length: 10\r\nIf-Match: \"1\"\r\n\r\nabc")
        assert request(p)[2] == b"\0first\xff"
        oversized = b"GET " + ROUTE.encode() + b" HTTP/1.1\r\nX: "
        assert raw(p, oversized + b"a" * (8192 - len(oversized))) == 431
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            futures = [pool.submit(request, p, "PUT", "Alice", "pw", data, {"If-Match": '"1"'})
                       for data in (b"winner-a", b"winner-b")]
            results = [f.result() for f in futures]
        assert sorted(r[0] for r in results) == [200, 412], results
        status, headers, data = request(p)
        assert status == 200 and headers["ETag"] == '"2"' and data in (b"winner-a", b"winner-b")
        assert request(p, "PUT", body=b"z" * LIMIT, headers={"If-Match": '"2"'})[0] == 200
        assert request(p)[2] == b"z" * LIMIT
        # Online guessing is throttled per account name; other accounts still work.
        for _ in range(10):
            assert request(p, user="bob", password="guess")[0] == 401
        status, headers, _ = request(p, user="Bob")
        assert status == 429 and headers.get("Retry-After") == "60", (status, headers)
        assert request(p)[0] == 200
        other = subprocess.run([SERVER, "--port=" + str(port()), "--discovery=0",
                                "--arena_accounts=" + str(accounts), "--sync_dir=" + str(directory),
                                "--sync_port=" + str(port())], stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=10)
        assert other.returncode != 0, "second instance acquired the same store"
        stop(proc)
        # A temporary file left by an interrupted upload is removed at startup.
        stale = directory / ".sync-1-1"
        stale.write_bytes(b"partial")
        proc = start(p, bridge, accounts, directory)
        assert not stale.exists() and (directory / ".sync-lock").exists()
        assert request(p, user="Bob")[0] == 404  # throttling does not survive a restart
        status, headers, data = request(p)
        assert status == 200 and headers["ETag"] == '"3"' and data == b"z" * LIMIT
        assert request(p, "PUT", body=b"", headers={"If-Match": '"3"'})[0] == 200
        assert request(p)[2] == b""
        stop(proc)
        proc = None
        # A symlink in place of an archive must never be followed.
        bob = directory / "426f62"
        bob.symlink_to(accounts)
        proc = start(p, bridge, accounts, directory)
        assert request(p, user="Bob")[0] == 500
        assert request(p, "PUT", user="Bob", body=b"x", headers={"If-None-Match": "*"})[0] == 500
        assert accounts.read_bytes() == original_accounts
        stop(proc)
        proc = None
        alice = directory / "416c696365"
        alice.write_bytes(b"\xff" * 8 + b"last")
        proc = start(p, bridge, accounts, directory)
        status, headers, data = request(p)
        assert status == 200 and headers["ETag"] == '"18446744073709551615"' and data == b"last"
        assert request(p, "PUT", body=b"x", headers={"If-Match": headers["ETag"]})[0] == 500
        stop(proc)
        proc = None
        alice.write_bytes(b"corrupt")
        proc = start(p, bridge, accounts, directory)
        assert request(p)[0] == 500
        assert request(p, "PUT", body=b"x", headers={"If-None-Match": "*"})[0] == 500
        stop(proc)
        proc = None

        # A plain save is a website-only snapshot, including after server restart.
        bob.unlink()
        web = ROOT / "web"
        web.mkdir()
        pk_data = ROOT / "pk.dat"
        pk_data.write_text("N\t1\nK\tAlice\t-1\t00000000\t70\t36220\t0\t" + "00" * 112 + "\n" +
                           "K\tGhost\t-1\t00000000\t9\t9\t0\t" + "00" * 112 + "\n")
        alice.write_bytes((1).to_bytes(8, "big") + save_archive(200, 149460, 2, 2, zipfile.ZIP_STORED))
        game_data = ROOT / "game"
        game_data.mkdir()
        (game_data / "unit.dat").write_bytes(b"".join(utf16_name(n, 0xa0) for n in ("Alpha", "Beta", "Gamma", "Delta")))
        (game_data / "area.dat").write_bytes(b"".join(utf16_name("Area %d" % (i // 5) if i % 5 == 0 else "x", 48) for i in range(15)))
        itemdata = bytearray(0x4af0 + 3 * 0x40)
        for offset, names in ((0x2b70, ("Sword", "Axe")), (0x4770, ("Plate",)), (0x4af0, ("Ring", "Amulet", "Charm"))):
            for index, name in enumerate(names):
                itemdata[offset + index * 0x40:offset + (index + 1) * 0x40] = utf16_name(name, 0x40)
        (game_data / "itemdata.dat").write_bytes(itemdata)
        options = ["--sync_tunnel=1", "--pk_web_root=" + str(web), "--pk_data=" + str(pk_data), "--pk_game_data=" + str(game_data)]
        proc = start(p, bridge, accounts, directory, options)
        def player(loot=None):
            for _ in range(100):  # startup replay can finish after the port opens
                try:
                    snapshot = json.loads((web / "data.json").read_text())
                    entry = next(x for x in snapshot["players"] if x["name"] == "Alice")
                    if loot is None or entry["loot"] == loot:
                        return entry, snapshot
                except (OSError, ValueError, StopIteration):
                    pass
                time.sleep(.05)
            raise AssertionError("expected data.json state not published")
        entry, snapshot = player(149460)
        assert all(x["name"] != "Ghost" for x in snapshot["players"])
        assert (entry["victoryPoints"], entry["loot"], entry["topUnit"], entry["location"]) == (200, 149460, "Gamma", "Area 2")
        assert entry["labLevel"] == 6
        assert entry["topItems"] == ["Charm", "Plate", "Axe", "Sword"]
        assert snapshot["leaderboards"]["allTimeOwners"]["entries"][0]["rank"] == 1
        new_save = save_archive(205, 152950, 1, 3, zipfile.ZIP_DEFLATED)
        assert request(p, "PUT", body=new_save, headers={"If-Match": '"1"'})[0] == 200
        entry, _ = player(152950)
        assert (entry["victoryPoints"], entry["topUnit"], entry["location"]) == (205, "Delta", "Area 1")
        assert request(p, "PUT", body=b"invalid", headers={"If-Match": '"2"'})[0] == 200
        entry, _ = player()
        assert (entry["victoryPoints"], entry["loot"]) == (205, 152950)
        stop(proc)
        (web / "data.json").unlink()
        proc = start(p, bridge, accounts, directory, options)
        entry, _ = player(36220)
        assert (entry["victoryPoints"], entry["loot"]) == (70, 36220)
        stop(proc)
        proc = None
        print("sync integration tests passed")
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
        shutil.rmtree(ROOT)


if __name__ == "__main__":
    main()

