import subprocess
import threading
import time

import pytest
import zstandard

from lab import SLOW, Client, noise, text, wait_for

BODY = text(50000)


@pytest.mark.parametrize("ae,want", [
    (None, None), ("", None), ("gzip", None), ("br", "br"), ("zstd", "zstd"), ("ZSTD", "zstd"),
    ("gzip, deflate, br, zstd", "zstd"), ("br;q=1, zstd;q=0.5", "br"), ("br;q=0.9,zstd;q=0.9", "zstd"),
    ("zstd;q=0", None), ("zstd;q=0.000, br;q=0.001", "br"), ("*", "zstd"), ("*;q=0, br", "br"),
    ("*, zstd;q=0", "br"), ("*;q=0", None), ("zstd-foo, notzstd, bro", None), ("zstd;q=2", None),
    ("zstd;q=0.5;q=1", None), ("br ; q=1.000", "br"), ('x;a="br, zstd"', None), ("identity", None),
])
def test_negotiation(stack, ae, want):
    s = stack()
    s.page("/", BODY)
    r = s.get("/", ae)
    assert r["content-encoding"] == want
    assert r.plain() == BODY
    assert r["vary"] == "Accept-Encoding"


def test_prefer_brotli_and_several_header_lines(stack):
    s = stack("zstd on\nbrotli on\nprefer brotli")
    s.page("/", BODY)
    assert s.get("/", "zstd, br")["content-encoding"] == "br"
    c = Client(s.port)
    c.sock.sendall(b"GET / HTTP/1.1\r\nHost: a\r\nAccept-Encoding: gzip\r\nAccept-Encoding: zstd\r\n\r\n")
    assert c.recv()["content-encoding"] == "zstd"


@pytest.mark.parametrize("ae", ["zstd", "br"])
@pytest.mark.parametrize("mode", ["length", "chunked", "trailers"])
def test_bodies(stack, ae, mode):
    s = stack()
    c = Client(s.port)      # one connection: what follows a bad end shows
    for i, body in enumerate([text(20), text(21), text(16384), text(3_000_000), noise(1_500_000), b"\0" * 5_000_000]):
        s.page(f"/{i}", body, mode=mode)
        c.send(f"/{i}", Accept_Encoding=ae)
        r = c.recv()
        assert r.status == 200 and r.complete and r["content-encoding"] == ae
        assert r.plain() == body
        assert r.trailers == (["x-sum: 42"] if mode == "trailers" else [])
        if i > 2 and i != 4:
            assert len(r.body) < len(body) / 3


@pytest.mark.parametrize("ae", ["zstd", "br"])
def test_tiny_chunks_and_empty(stack, ae):
    s = stack()
    s.page("/a", text(3000), mode="chunked", step=7)
    s.page("/b", b"", mode="chunked")
    s.page("/c", b"")
    assert s.get("/a", ae).plain() == text(3000)
    r = s.get("/b", ae)
    assert r.complete and (r.body == b"" or r.plain() == b"")
    r = s.get("/c", ae)
    assert r["content-encoding"] is None and r["content-length"] == "0"


@pytest.mark.parametrize("ae", ["zstd", "br"])
def test_slow_client(stack, ae):
    s = stack()
    body = noise(3_000_000)
    s.page("/", body)
    c = Client(s.port, rcvbuf=4096)
    c.send("/", Accept_Encoding=ae)
    time.sleep(0.5)
    r = c.recv(slow=0.0002)
    assert r.complete and r.plain() == body


@pytest.mark.parametrize("ae", ["zstd", "br"])
def test_first_part_is_not_kept_back(stack, ae):
    """a server that writes bit by bit, for example server-sent events"""
    s = stack("zstd on\nbrotli on\ntypes text/event-stream")
    s.page("/", b"data: one\n\ndata: two\n\n", "text/event-stream", mode="gated", step=11)
    c = Client(s.port, timeout=5)
    c.send("/", Accept_Encoding=ae)
    c.head()
    got = c.chunk()
    if ae == "zstd":
        d = zstandard.ZstdDecompressor().decompressobj()
        out = d.decompress(got)
    else:
        import brotli
        d = brotli.Decompressor()
        out = d.process(got)
    assert out == b"data: one\n\n"
    s.up.gate.set()


@pytest.mark.parametrize("mode", ["short", "stall"])
def test_server_breaks_off(stack, mode):
    s = stack(be="timeout server 1s")
    s.page("/", text(200000), mode=mode)
    r = s.get("/", "zstd")
    assert not r.complete, "the client must see that something is missing"


def test_client_breaks_off(stack):
    s = stack()
    s.page("/", noise(5_000_000))
    for _ in range(20):
        c = Client(s.port, rcvbuf=4096)
        c.send("/", Accept_Encoding="br")
        c.sock.recv(100)
        c.close()
    s.page("/ok", BODY)
    assert s.get("/ok", "br").plain() == BODY


@pytest.mark.parametrize("kw,compressed", [
    ({}, True), ({"status": 201}, True), ({"status": 403}, True), ({"status": 404}, True),
    ({"status": 206}, False), ({"status": 500}, False), ({"status": 301}, False),
    ({"ctype": "TEXT/HTML ; charset=utf-8"}, True), ({"ctype": "application/wasm"}, True),
    ({"ctype": "text/htmlx"}, False), ({"ctype": "image/png"}, False), ({"ctype": None}, False),
    ({"headers": ["Content-Encoding: gzip"]}, False),
    ({"headers": ["Cache-Control: public, no-transform"]}, False),
    ({"headers": ["ETag: bad"]}, False), ({"body": text(19)}, False), ({"body": text(20)}, True),
    ({"body": text(5), "mode": "chunked"}, True), ({"mode": "close"}, False),
])
def test_which_responses(stack, kw, compressed):
    s = stack()
    kw = {"body": BODY, **kw}
    s.page("/", **kw)
    r = s.get("/", "zstd")
    assert r.status == kw.get("status", 200)
    if compressed:
        assert r["content-encoding"] == "zstd" and r.plain() == kw["body"]
    else:
        assert r["content-encoding"] != "zstd" and r.body == kw["body"]


def test_no_body(stack):
    s = stack()
    s.page("/", BODY)
    for st in (204, 304):
        s.page(f"/{st}", status=st)
        assert s.get(f"/{st}", "zstd")["content-encoding"] is None
    r = s.get("/", "zstd", method="HEAD")
    assert r["content-encoding"] is None and r["content-length"] == str(len(BODY))
    r = s.get("/", "zstd", version="1.0")
    assert r["content-encoding"] is None and r.body == BODY and r["vary"] == "Accept-Encoding"


def test_headers(stack):
    s = stack()
    s.page("/", BODY, headers=['ETag: "abc"', "Accept-Ranges: bytes", "Content-MD5: x", "Repr-Digest: y",
                               "Vary: Origin", "X-Other: 1"])
    r = s.get("/", "zstd")
    assert r["etag"] == 'W/"abc"' and r["vary"] == "Origin, Accept-Encoding" and r["x-other"] == "1"
    for h in ("accept-ranges", "content-md5", "repr-digest", "content-length"):
        assert r[h] is None
    r = s.get("/", "gzip")
    assert r["etag"] == '"abc"' and r["accept-ranges"] == "bytes" and r["vary"] == "Origin, Accept-Encoding"
    s.page("/", BODY, headers=["Vary: *"])
    assert s.get("/", "zstd")["vary"] == "*"


def test_separate_settings(stack):
    s = stack("zstd on\nzstd-types text/css\nzstd-min-length 1000\nbrotli on\nbrotli-types *\nbrotli-min-length 100")
    s.page("/css", text(1000), "text/css")
    s.page("/small", text(999), "text/css")
    s.page("/any", text(100), "x/y")
    s.page("/grpc", text(1000), "application/grpc+proto")
    ae = "zstd, br"
    assert s.get("/css", ae)["content-encoding"] == "zstd"
    assert s.get("/small", ae)["content-encoding"] == "br"
    assert s.get("/any", ae)["content-encoding"] == "br"
    assert s.get("/grpc", ae)["content-encoding"] is None


@pytest.mark.parametrize("ae,lines", [
    ("zstd", "zstd-comp-level -5"), ("zstd", "zstd-comp-level 9"), ("zstd", "zstd-comp-level 22"),
    ("br", "brotli-comp-level 0"), ("br", "brotli-comp-level 11"), ("br", "brotli-window 1k"),
    ("br", "brotli-window 16m"),
])
@pytest.mark.parametrize("mode", ["length", "chunked"])
def test_levels(stack, ae, lines, mode):
    # the highest ones take longer for one call than HAProxy likes, which is known
    s = stack("zstd on\nbrotli on\n" + lines, glob="warn-blocked-traffic-after 1s")
    body = text(100000)
    s.page("/", body, mode=mode)
    r = s.get("/", ae)      # plain() refuses a window that browsers would
    assert r["content-encoding"] == ae and r.plain() == body


def test_dictionary(stack, tmp_path):
    d = b"".join(b'{"customer":"name-%d","status":"active"},' % i for i in range(300))
    (tmp_path / "dict").write_bytes(d)
    body = b'{"customer":"name-7","status":"active"},{"customer":"name-8","status":"active"}'
    s = stack(f"zstd on\nzstd-dict-file {tmp_path}/dict\nzstd-comp-level 3")
    t = stack("zstd on\nzstd-comp-level 3")
    for x in (s, t):
        x.page("/", body)
    a, b = s.get("/", "zstd"), t.get("/", "zstd")
    assert a.plain(d) == body == b.plain()
    assert len(a.body) < len(b.body)


def test_variables_for_logs(stack):
    s = stack()
    s.page("/", BODY)
    r = s.get("/", "zstd")
    s.get("/", "gzip")
    log = wait_for(lambda: len(s.logs()) >= 2 and s.logs())
    algo, n_in, n_out, ratio = log[0][2].split(" ")
    assert (algo, int(n_in), int(n_out)) == ("zstd", len(BODY), len(r.body))
    assert ratio == "%d.%03d" % (len(BODY) // len(r.body), len(BODY) * 1000 // len(r.body) % 1000)
    assert log[1][2].split() == ["-"] * 4 or not log[1][2].strip()


def test_profile_per_request(stack):
    s = stack("zstd on", more="recode-profile other\n    brotli on\n",
              fe="filter recode web\nhttp-request set-var(txn.recode.profile) str(off) if { path /off }\n"
                 "http-request set-var(txn.recode.profile) str(other) if { path /other }\n"
                 "http-request set-var(txn.recode.profile) str(gone) if { path /gone }")
    for u in ("/", "/off", "/other", "/gone"):
        s.page(u, BODY)
    got = {u: s.get(u, "zstd, br")["content-encoding"] for u in s.up.pages}
    assert got == {"/": "zstd", "/off": None, "/other": "br", "/gone": "zstd"}
    assert s.get("/off", "zstd")["vary"] is None


def test_offload(stack):
    s = stack("zstd on\noffload on")
    s.page("/", BODY)
    assert s.get("/", "zstd").plain() == BODY
    assert "accept-encoding" not in s.up.seen[-1][2]
    s = stack("zstd on")
    s.get("/", "zstd")
    assert s.up.seen[-1][2]["accept-encoding"] == "zstd"


GZIP = "compression algo gzip\ncompression type text/html text/css"


@pytest.mark.parametrize("extra", ["", "\ncompression offload"])
def test_gzip_for_the_others(stack, extra):
    """together with HAProxy's own compression"""
    s = stack(fe="filter recode web\nfilter compression\n" + GZIP + extra)
    s.page("/", BODY)
    s.page("/css", BODY, "text/css")
    for uri, ae, want in [("/", "gzip", "gzip"), ("/", "gzip, zstd", "zstd"), ("/", "gzip, br", "br"),
                          ("/", None, None), ("/css", "gzip, zstd", "gzip")]:
        r = s.get(uri, ae)
        assert r["content-encoding"] == want, (uri, ae)
        assert r.plain() == BODY


def test_gzip_first_is_not_compressed_twice(stack):
    s = stack(fe="filter compression\nfilter recode web\n" + GZIP)
    s.page("/", BODY)
    assert s.get("/", "gzip, zstd").plain() == BODY
    assert s.get("/", "zstd")["content-encoding"] == "zstd"


@pytest.mark.parametrize("fe,be", [
    ("", "filter recode web"), ("filter recode web", "filter recode web"),
    ("filter bwlim-out lim default-limit 2m default-period 1s\nhttp-response set-bandwidth-limit lim\nfilter recode web", ""),
    ("filter recode web\nfilter bwlim-out lim default-limit 300k default-period 1s\nhttp-response set-bandwidth-limit lim", ""),
])
@pytest.mark.parametrize("ae", ["zstd", "br"])
def test_among_other_filters(stack, fe, be, ae):
    s = stack(fe=fe, be=be)
    body = text(1_000_000)
    for mode in ("length", "trailers"):
        s.page("/", body, mode=mode)
        r = s.get("/", ae)
        assert r.complete and r["content-encoding"] == ae and r.plain() == body


def test_behind_the_cache(stack):
    s = stack(fe="filter cache c\nfilter recode web\nhttp-request cache-use c\nhttp-response cache-store c",
              more="cache c\n    total-max-size 4\n    max-object-size 1000000\n    max-age 60\n")
    s.page("/", BODY, headers=["Cache-Control: max-age=60"])
    for ae, want in [("zstd", "zstd"), ("br", "br"), (None, None), ("zstd", "zstd")]:
        r = s.get("/", ae)
        assert r["content-encoding"] == want and r.plain() == BODY
    assert len(s.up.seen) == 1


def test_http2(stack, tmp_path):
    s = stack()
    body = text(2_000_000)
    s.page("/", body, mode="chunked")
    s.page("/t", body, mode="trailers")
    for uri in ("/", "/t"):
        for ae in ("zstd", "br"):
            r = subprocess.run(["curl", "-sS", "--http2-prior-knowledge", "-D", "-", "-o", tmp_path / "o",
                                "-H", f"Accept-Encoding: {ae}", f"http://127.0.0.1:{s.h2port}{uri}"],
                               capture_output=True, text=True, timeout=30)
            assert r.returncode == 0, r.stderr
            assert f"content-encoding: {ae}" in r.stdout
            data = (tmp_path / "o").read_bytes()
            import brotli
            out = brotli.decompress(data) if ae == "br" else zstandard.ZstdDecompressor().decompressobj().decompress(data)
            assert out == body


def test_many_at_once(stack):
    s = stack(threads=4)
    bodies = {f"/{i}": text(1000 + 37777 * i) for i in range(8)}
    for u, b in bodies.items():
        s.page(u, b, mode="chunked" if len(b) % 2 else "length")
    errs = []

    def go(k):
        c = Client(s.port)
        for i in range(40 // SLOW):
            u = f"/{(i + k) % 8}"
            c.send(u, Accept_Encoding=["zstd", "br", "gzip"][(i + k) % 3])
            r = c.recv()
            if not r or not r.complete or r.plain() != bodies[u]:
                errs.append((k, i, u))
                return
    ts = [threading.Thread(target=go, args=(k,)) for k in range(24)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    assert not errs
