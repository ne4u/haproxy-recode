"""Test stack: HAProxy with the addon, an upstream, a raw client."""
import itertools
import os
import re
import signal
import socket
import subprocess
import threading
import time
from pathlib import Path

import brotli
import zstandard

ROOT = Path(__file__).resolve().parent.parent
HAPROXY = os.environ.get("HAPROXY", str(ROOT / "build/plain/haproxy"))
SLOW = 4 if "asan" in HAPROXY else 1


def text(n):
    """n bytes that name their own offset, so that a lost, doubled or moved
    piece shows; compresses well"""
    return b"".join(b"%07x\n" % i for i in range(0, n + 8, 8))[:n]


def noise(n):
    """does not compress at all"""
    import random
    return random.Random(n).randbytes(n)


def wait_for(fn, timeout=8, what="condition"):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if r := fn():
            return r
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {what}")


_ports = itertools.count()


def free_port():
    base = 10000 + 1000 * int(os.environ.get("PYTEST_XDIST_WORKER", "gw0")[2:])
    while True:
        port = base + next(_ports) % 1000
        with socket.socket() as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                pass


class Page:
    """How to answer: <mode> is length, chunked, trailers, close, short (half,
    then closes), stall (half, then silence) or gated (the second half waits
    for the upstream's gate)."""

    def __init__(self, body=b"", ctype="text/html", mode="length", status=200, headers=(), step=30000):
        self.body, self.ctype, self.mode, self.status = body, ctype, mode, status
        self.headers, self.step = headers, step


class Upstream:
    def __init__(self):
        self.sock = socket.create_server(("127.0.0.1", 0), backlog=512)
        self.port = self.sock.getsockname()[1]
        self.gate = threading.Event()
        self.pages, self.seen = {}, []
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        with c, c.makefile("rb") as f:
            try:
                while self.one(c, f):
                    pass
            except OSError:
                pass

    def one(self, c, f):
        line = f.readline()
        if not line:
            return False
        method, uri, _ = line.decode().split(" ", 2)
        hdrs = {}
        while (h := f.readline()) not in (b"\r\n", b""):
            k, v = h.decode("latin-1").rstrip("\r\n").split(":", 1)
            hdrs[k.lower()] = v.strip()
        self.seen.append((method, uri, hdrs))
        p = self.pages.get(uri.split("?")[0]) or Page(b"nothing here, sorry", "text/x-none", status=404)
        out = [f"HTTP/1.1 {p.status} X"]
        if p.ctype:
            out.append(f"Content-Type: {p.ctype}")
        out += p.headers
        chunked = p.mode in ("chunked", "trailers", "gated")
        if chunked:
            out.append("Transfer-Encoding: chunked")
        elif p.mode == "close":
            out.append("Connection: close")
        elif p.status not in (204, 304):
            out.append(f"Content-Length: {len(p.body)}")
        c.sendall("\r\n".join(out).encode() + b"\r\n\r\n")
        if method == "HEAD" or p.status in (204, 304):
            return True
        if chunked:
            for i in range(0, len(p.body), p.step):
                if p.mode == "gated" and i and not self.gate.is_set():
                    self.gate.wait(20)
                d = p.body[i:i + p.step]
                c.sendall(b"%x\r\n" % len(d) + d + b"\r\n")
            c.sendall(b"0\r\n" + (b"X-Sum: 42\r\n" if p.mode == "trailers" else b"") + b"\r\n")
        elif p.mode in ("short", "stall"):
            c.sendall(p.body[:len(p.body) // 2])
            if p.mode == "stall":
                self.gate.wait(20)
            return False
        else:
            c.sendall(p.body)
        return p.mode != "close"

    def close(self):
        self.gate.set()
        self.sock.close()


class Response:
    def __init__(self, status, headers, body, complete, trailers):
        self.status, self.headers, self.body = status, headers, body
        self.complete, self.trailers = complete, trailers

    def __getitem__(self, name):
        vals = [v for k, v in self.headers if k == name.lower()]
        return ", ".join(vals) if vals else None

    def plain(self, dict_data=None):
        """the body without its content coding"""
        enc = self["content-encoding"]
        if enc == "br":
            return brotli.decompress(self.body)
        if enc == "zstd":
            d = zstandard.ZstdDecompressor(
                dict_data=dict_data and zstandard.ZstdCompressionDict(dict_data),
                max_window_size=1 << 23).decompressobj()
            out = d.decompress(self.body)
            assert d.eof and not d.unused_data
            return out
        if enc == "gzip":
            import gzip
            return gzip.decompress(self.body)
        assert enc is None
        return self.body


class Client:
    """One connection, raw HTTP/1.x, so that framing errors are seen."""

    def __init__(self, port, rcvbuf=None, timeout=30):
        self.sock = socket.socket()
        if rcvbuf:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.sock.settimeout(timeout)
        self.sock.connect(("127.0.0.1", port))
        self.buf = b""

    def send(self, uri, method="GET", version="1.1", **headers):
        h = [f"{method} {uri} HTTP/{version}", "Host: test.example"]
        h += [f"{k.replace('_', '-')}: {v}" for k, v in headers.items()]
        self.sock.sendall("\r\n".join(h).encode() + b"\r\n\r\n")

    def more(self):
        d = self.sock.recv(65536)
        self.buf += d
        return bool(d)

    def until(self, sep):
        while sep not in self.buf:
            if not self.more():
                return None
        out, self.buf = self.buf.split(sep, 1)
        return out

    def exact(self, n, slow=0):
        parts, have = [self.buf[:n]], len(self.buf[:n])
        self.buf = self.buf[n:]
        while have < n:
            if slow:
                time.sleep(slow)
            d = self.sock.recv(min(65536, n - have))
            if not d:
                return b"".join(parts), False
            parts.append(d)
            have += len(d)
        return b"".join(parts), True

    def head(self):
        raw = self.until(b"\r\n\r\n")
        if raw is None:
            return None, []
        lines = raw.decode("latin-1").split("\r\n")
        return int(lines[0].split(" ")[1]), [
            (k.lower(), v.strip()) for k, v in (x.split(":", 1) for x in lines[1:])]

    def chunk(self, slow=0):
        size = self.until(b"\r\n")
        if size is None:
            return None
        n = int(size, 16)
        if not n:
            return b""
        data, ok = self.exact(n + 2, slow)
        return data[:-2] if ok else None

    def recv(self, head=False, slow=0):
        status, hdrs = self.head()
        if status is None:
            return None
        r = Response(status, hdrs, b"", True, [])
        if head or status in (204, 304):
            return r
        if r["transfer-encoding"] == "chunked":
            assert r["content-length"] is None
            parts = []
            while True:
                d = self.chunk(slow)
                if not d:
                    break
                parts.append(d)
            r.body, r.complete = b"".join(parts), d is not None
            while r.complete and (t := self.until(b"\r\n")):
                r.trailers.append(t.decode())
        elif r["content-length"] is not None:
            r.body, r.complete = self.exact(int(r["content-length"]), slow)
        else:
            while self.more():
                pass
            r.body, self.buf = self.buf, b""
        return r

    def close(self):
        self.sock.close()


class Stack:
    """<profile>: the lines of recode-profile "web". The placeholders <fe> and
    <be> take more lines for the two proxies."""

    def __init__(self, tmp, profile="zstd on\nbrotli on", fe="filter recode web", be="", glob="",
                 more="", threads=2, server="", start=True):
        self.tmp, self.up, self.port = tmp, Upstream(), free_port()
        self.h2port = free_port()
        nl = "\n    "
        self.cfg = f"""global
    log stderr format raw daemon
    nbthread {threads}
    stats socket {tmp}/sock level admin
    {glob.replace(chr(10), nl)}
defaults
    mode http
    log global
    option dontlognull
    timeout connect 5s
    timeout client 20s
    timeout server 20s
recode-profile web
    {profile.replace(chr(10), nl)}
{more}
frontend fe
    bind 127.0.0.1:{self.port}
    bind 127.0.0.1:{self.h2port} proto h2
    log-format "LOG %ST %tsc %B [%[var(txn.recode.algo)] %[var(txn.recode.in)] %[var(txn.recode.out)] %[var(txn.recode.ratio)]]"
    {fe.replace(chr(10), nl)}
    default_backend be
backend be
    {be.replace(chr(10), nl)}
    server s 127.0.0.1:{self.up.port} {server}
"""
        self.conf = Path(tmp) / "haproxy.cfg"
        self.conf.write_text(self.cfg)
        self.log = Path(tmp) / "log"
        self.proc = None
        if start:
            self.start()

    def check(self):
        r = subprocess.run([HAPROXY, "-c", "-f", str(self.conf)], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def start(self):
        with open(self.log, "wb") as out:
            self.proc = subprocess.Popen([HAPROXY, "-db", "-f", str(self.conf)], stdout=out, stderr=out)

        def up():
            assert self.proc.poll() is None, self.log.read_text()
            try:
                socket.create_connection(("127.0.0.1", self.port), 1).close()
                return True
            except OSError:
                return False
        wait_for(up, 15, "haproxy")

    def page(self, uri, *a, **kw):
        self.up.pages[uri] = Page(*a, **kw)

    def get(self, uri, ae=None, method="GET", version="1.1", **headers):
        c = Client(self.port)
        if ae is not None:
            headers["Accept_Encoding"] = ae
        c.send(uri, method, version, **headers)
        r = c.recv(head=method == "HEAD")
        c.close()
        return r

    def cli(self, cmd):
        """a command for the admin socket"""
        with socket.socket(socket.AF_UNIX) as c:
            c.connect(f"{self.tmp}/sock")
            c.sendall(cmd.encode() + b"\n")
            return b"".join(iter(lambda: c.recv(65536), b"")).decode()

    def sessions(self):
        """by the port of their client"""
        return {m[2]: m[1] for m in re.finditer(r"^(0x\w+): proto=tcpv4 src=[\d.]+:(\d+) ",
                                                self.cli("show sess"), re.M)}

    def kill(self, *clients):
        """ends their sessions; returns how many there were"""
        have = self.sessions()
        ids = [have[p] for c in clients if (p := str(c.sock.getsockname()[1])) in have]
        for i in ids:
            self.cli(f"shutdown session {i}")
        return len(ids)

    def logs(self):
        return re.findall(r"^LOG (\S+) (\S+) \d+ \[(.*)\]$", self.log.read_text(errors="replace"), re.M)

    def stop(self):
        self.up.close()
        if not self.proc:
            return
        alive = self.proc.poll() is None
        self.proc.send_signal(signal.SIGUSR1)       # a soft stop runs all the clean-up
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("haproxy did not stop:\n" + self.log.read_text()[-3000:])
        log = self.log.read_text(errors="replace")
        assert alive, "haproxy died:\n" + log[-6000:]
        assert self.proc.returncode == 0, f"exit {self.proc.returncode}:\n" + log[-6000:]
        assert "Sanitizer" not in log and "runtime error" not in log and "WARNING! thread" not in log, log[-6000:]
