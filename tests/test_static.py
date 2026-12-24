import os
from pathlib import Path

import brotli
import pytest
import zstandard

from lab import noise, text

CSS = text(5000)


@pytest.fixture
def root(tmp_path):
    r = tmp_path / "www"
    (r / "a").mkdir(parents=True)
    (r / "a/app.css.br").write_bytes(brotli.compress(CSS))
    (r / "a/app.css.zst").write_bytes(zstandard.compress(CSS))
    (r / "only.js.br").write_bytes(brotli.compress(b"js"))
    (r / "sp ace.txt.zst").write_bytes(zstandard.compress(b"space"))
    (r / "big.bin.zst").write_bytes(zstandard.compress(noise(2_000_000)))
    (r / "x.foo.br").write_bytes(brotli.compress(b"foo"))
    (r / "é.txt.br").write_bytes(brotli.compress(b"accent"))
    (r / "@x+y.txt.br").write_bytes(brotli.compress(b"signs"))
    (r / "[id] 100%.txt.br").write_bytes(brotli.compress(b"odd"))
    (tmp_path / "secret.br").write_bytes(b"secret")
    os.utime(r / "a/app.css.br", (1_700_000_000, 1_700_000_000))
    return r


ON = "zstd on\nbrotli on\ntypes text/css\nzstd-static on\nbrotli-static on\nstatic-root {}"
FE = "filter recode web\nhttp-request serve-precompressed web"


def test_choice(stack, root):
    s = stack(ON.format(root), FE)
    s.page("/a/app.css", CSS, "text/css")
    r = s.get("/a/app.css?v=1", "br")
    assert r.status == 200 and r.plain() == CSS and r["content-type"] == "text/css"
    assert r["vary"] == "Accept-Encoding" and r["last-modified"] == "Tue, 14 Nov 2023 22:13:20 GMT"
    assert int(r["content-length"]) == len(r.body)
    assert s.get("/a/app.css", "br, zstd")["content-encoding"] == "zstd"
    assert s.get("/only.js", "br, zstd")["content-encoding"] == "br"
    assert s.get("/sp%20ace.txt", "zstd").plain() == b"space"
    assert s.get("/big.bin", "zstd").plain() == noise(2_000_000)
    assert not s.up.seen
    r = s.get("/a/app.css", "gzip")
    assert r.body == CSS and r["vary"] == "Accept-Encoding" and len(s.up.seen) == 1


def test_one_spelling(stack, root):
    """a file cannot be had under a name that a rule on the path does not see"""
    s = stack(ON.format(root), "filter recode web\nhttp-request deny if { path_beg /a/ }\n"
              "http-request serve-precompressed web")
    assert s.get("/a/app.css", "br").status == 403
    for uri in ("/%61/app.css", "/a%2Fapp.css", "/a%2fapp.css", "/%61%2Fapp.css", "//a/app.css", "/./a/app.css"):
        assert s.get(uri, "br").status == 404, uri
    for uri, body in (("/%C3%A9.txt", b"accent"), ("/@x+y.txt", b"signs"), ("/%5Bid%5D%20100%25.txt", b"odd")):
        assert s.get(uri, "br").plain() == body


@pytest.mark.parametrize("uri", ["/a/", "/", "/none.css", "/../secret", "/%2e%2e/secret", "/a/app.css%00",
                                 "/a/app.css%zz", "/a//app.css", "/a/app.css.br", "/a",
                                 "/%61/app.css", "/a%2Fapp.css", "/a/app%2ecss", "/a/app%2Ecss", "/%c3%a9.txt",
                                 "/a/app.css%", "/a/app.css%2", "/%40x+y.txt", "/@x%2By.txt"])
def test_misses_go_on(stack, root, uri):
    s = stack(ON.format(root), FE)
    assert s.get(uri, "br").status == 404 and len(s.up.seen) == 1


def test_methods(stack, root):
    s = stack(ON.format(root), FE)
    r = s.get("/a/app.css", "br", method="HEAD")
    assert r.status == 200 and int(r["content-length"]) > 0 and r["content-encoding"] == "br"
    assert not s.up.seen
    s.get("/a/app.css", "br", method="DELETE")
    assert len(s.up.seen) == 1


def test_always(stack, root):
    s = stack(ON.replace("brotli-static on", "brotli-static always").format(root), FE)
    r = s.get("/only.js")
    assert r["content-encoding"] == "br" and r.plain() == b"js" and r["vary"] is None
    assert s.get("/a/app.css", "zstd")["content-encoding"] == "zstd"


def test_conditions(stack, root):
    s = stack(ON.format(root), FE)
    r = s.get("/a/app.css", "br")
    tag, date, n = r["etag"], r["last-modified"], len(r.body)
    for h, want in [({"If_None_Match": tag}, 304), ({"If_None_Match": f'"x", W/{tag}'}, 304),
                    ({"If_None_Match": "*"}, 304), ({"If_None_Match": '"x"', "If_Modified_Since": date}, 200),
                    ({"If_Modified_Since": date}, 304),
                    ({"If_Modified_Since": "Tue, 14 Nov 2023 22:13:19 GMT"}, 200)]:
        x = s.get("/a/app.css", "br", **h)
        assert x.status == want, h
        assert x["etag"] == tag and x["vary"] == "Accept-Encoding"
    assert s.get("/a/app.css", "zstd")["etag"] != tag
    for rng, want in [("bytes=0-9", r.body[:10]), ("bytes=5-", r.body[5:]), ("bytes=-7", r.body[-7:]),
                      ("bytes=3-999999999999", r.body[3:]), ("bytes=-999999", r.body)]:
        x = s.get("/a/app.css", "br", Range=rng)
        assert x.status == 206 and x.body == want
        a = n - len(want) if rng != "bytes=0-9" else 0
        assert x["content-range"] == f"bytes {a}-{a + len(want) - 1}/{n}"
    for rng in ("bytes=9-3", "bytes=0-1,3-4", "lines=1-2", "bytes=x-"):
        assert s.get("/a/app.css", "br", Range=rng).status == 200
    x = s.get("/a/app.css", "br", Range=f"bytes={n}-")
    assert x.status == 416 and x["content-range"] == f"bytes */{n}"
    assert s.get("/a/app.css", "br", Range="bytes=0-1", If_Range='"old"').status == 200
    assert s.get("/a/app.css", "br", Range="bytes=0-1", If_Range=tag).status == 206


def test_types(stack, root):
    s = stack(ON.format(root) + "\nstatic-type foo x/foo\nstatic-type js x/js", FE)
    assert s.get("/x.foo", "br")["content-type"] == "x/foo"
    assert s.get("/only.js", "br")["content-type"] == "x/js"
    assert s.get("/big.bin", "zstd")["content-type"] == "application/octet-stream"


def test_condition_and_chroot(stack, root):
    s = stack(ON.format(root), "http-request serve-precompressed web if { path_beg /a/ }", glob=f"chroot {root.parent}")
    assert s.get("/a/app.css", "br")["content-encoding"] == "br"
    assert s.get("/only.js", "br").status == 404


def test_too_large(stack, root):
    s = stack(ON.format(root) + "\nstatic-max-size 100k", FE, start=False)
    rc, out = s.check()
    assert rc and "static-max-size" in out


@pytest.mark.parametrize("profile,fe,want", [
    ("zstd maybe", "", "invalid value 'maybe'"), ("zstd-comp-level 0", "", "zstd-comp-level"),
    ("zstd-comp-level 23", "", "zstd-comp-level"), ("brotli-comp-level 12", "", "brotli-comp-level"),
    ("brotli-window 3k", "", "brotli-window"), ("brotli on off", "", "too many"), ("gzip on", "", "unknown keyword"),
    ("zstd-types", "", "missing"), ("zstd-static on", "", "static-root"), ("webp-quality 101", "", "webp-quality"),
    ("zstd-dict-file /nonexistent", "", "cannot read"), ("static-root /nonexistent\nzstd-static on", "", "cannot open"),
    ("zstd on", "filter recode nope", "no recode-profile named 'nope'"), ("zstd on", "filter recode", "expects the name"),
    ("zstd on", "http-request serve-precompressed nope", "no recode-profile named"),
    ("zstd on", "http-request serve-precompressed web", "neither"),
    ("zstd on\nrecode-profile web", "", "exists already"),
])
def test_config_errors(stack, profile, fe, want):
    rc, out = stack(profile, fe, start=False).check()
    assert rc and want in out, out


def test_config_warning(stack):
    rc, out = stack("brotli on\nbrotli-comp-level 11", start=False).check()
    assert rc == 0 and "holds up all traffic" in out


@pytest.mark.parametrize("name", ["README.md", "examples/compression.cfg", "examples/precompressed.cfg",
                                  "examples/webp.cfg"])
def test_examples(stack, tmp_path, name):
    cfg = (Path(__file__).parent.parent / name).read_text()
    if name == "README.md":
        cfg = next(b for b in cfg.split("```haproxy\n") if b.startswith("global")).split("```")[0]
    s = stack(start=False)
    s.conf.write_text(cfg.replace("/srv/www", str(tmp_path)))
    rc, out = s.check()
    assert rc == 0 and "WARNING" not in out, out
