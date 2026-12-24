import io
import struct
import threading
import time

import pytest
from PIL import Image, ImageChops, ImageSequence

from lab import SLOW, wait_for
from test_webp import ON, WEBP, alike, load, photo, picture, save

RED, GREEN, BLUE, WHITE, NONE = range(5)
COLORS = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255), (9, 9, 9)]


def frame(color, box=(0, 0, 64, 64), dispose=0, delay=10, clear=None, interlace=False, stop=None):
    """One frame. <color> is an index, or a function of x and y. The codes are
    8 bits wide and hardly compressed: a reset comes before they would grow."""
    x0, y0, w, h = box
    rows = [bytes(color(x, y) if callable(color) else color for x in range(w)) for y in range(h)]
    if interlace:
        rows = [rows[y] for a, b in ((0, 8), (4, 8), (2, 4), (1, 2)) for y in range(a, h, b)]
    px = b"".join(rows)[:stop]
    codes = b"".join(b"\x80" + px[i:i + 100] for i in range(0, len(px), 100)) + b"\x81"
    out = b"\x21\xf9\x04" + struct.pack("<BHB", dispose << 2 | (clear is not None), delay, clear or 0) + b"\0"
    out += b"\x2c" + struct.pack("<HHHHB", x0, y0, w, h, 0x40 if interlace else 0) + b"\x07"
    return out + b"".join(bytes([len(c)]) + c for c in (codes[i:i + 255] for i in range(0, len(codes), 255))) + b"\0"


def gif(*frames, size=(64, 64), loops=None, end=b";", late_loops=False):
    pal = b"".join(bytes(c) for c in COLORS).ljust(3 * 128, b"\0")
    ext = b"" if loops is None else b"\x21\xff\x0bNETSCAPE2.0\x03\x01" + struct.pack("<H", loops) + b"\0"
    body = b"".join(frames)
    return b"GIF89a" + struct.pack("<HHBBB", *size, 0xf6, 0, 0) + pal + (body + ext if late_loops else ext + body) + end


def fetch(s, data, uri="/g", mode="length"):
    s.page(uri, data, "image/gif", mode=mode)
    return s.get(uri, Accept=WEBP)


def frames(im):
    return [(f.convert("RGBA"), f.info["duration"]) for f in ImageSequence.Iterator(im)]


def near(got, want):
    if want == NONE:
        return got[3] == 0
    return got[3] == 255 and all(abs(a - b) < 30 for a, b in zip(got, COLORS[want]))


def check(im, *want):
    """<want>: for each frame, the colour in the middle of each quarter"""
    fs = frames(im)
    assert len(fs) == len(want)
    for i, ((f, _), w) in enumerate(zip(fs, want)):
        got = [f.getpixel(p) for p in ((16, 16), (48, 16), (16, 48), (48, 48))]
        assert all(near(g, c) for g, c in zip(got, w)), (i, got, w)


@pytest.mark.parametrize("mode", ["length", "chunked"])
def test_still(stack, mode):
    s = stack(ON)
    im = photo(picture())
    data = save(im.quantize(256), "GIF")
    for _ in range(2):              # the second one comes from the cache
        r = fetch(s, data, mode=mode)
        out = load(r)
        assert not getattr(out, "is_animated", False) and out.size == im.size
        assert alike(out, im) and len(r.body) < len(data) and r["vary"] == "Accept"
    r = s.get("/g", Accept="image/*")
    assert r.body == data and r["content-type"] == "image/gif" and r["vary"] == "Accept"
    log = wait_for(lambda: len(s.logs()) >= 3 and s.logs())
    assert log[0][2].split()[:2] == ["webp", str(len(data))]


def test_animated(stack):
    ims = [photo(ImageChops.offset(picture(320, 240), 20 * i, 0)) for i in range(8)]
    b = io.BytesIO()
    qs = [i.quantize(128) for i in ims]
    qs[0].save(b, "GIF", save_all=True, append_images=qs[1:], duration=[40 + 10 * i for i in range(8)], loop=0)
    r = fetch(stack(ON), b.getvalue())
    im = load(r)
    got = frames(im)
    assert len(r.body) < len(b.getvalue()) and im.info["loop"] == 0
    assert [d for _, d in got] == [40 + 10 * i for i in range(8)]
    assert all(alike(f, w) for (f, _), w in zip(got, ims))


def test_disposal(stack):
    """what a frame leaves behind for the next one"""
    s = stack(ON)
    left, corner, low = (0, 0, 32, 64), (32, 32, 32, 32), (0, 32, 32, 32)
    for keep in (0, 1):
        check(load(fetch(s, gif(frame(RED, dispose=keep), frame(GREEN, left, dispose=keep), frame(BLUE, corner)))),
              (RED,) * 4, (GREEN, RED, GREEN, RED), (GREEN, RED, GREEN, BLUE))
    check(load(fetch(s, gif(frame(RED), frame(GREEN, left, dispose=2), frame(BLUE, corner)))),
          (RED,) * 4, (GREEN, RED, GREEN, RED), (NONE, RED, NONE, BLUE))
    for back in (3, 4):
        check(load(fetch(s, gif(frame(RED), frame(GREEN, left, dispose=back), frame(BLUE, corner, dispose=back),
                                frame(WHITE, low)))),
              (RED,) * 4, (GREEN, RED, GREEN, RED), (RED, RED, RED, BLUE), (RED, RED, WHITE, RED))


def test_transparent_and_interlaced(stack):
    s = stack(ON)
    half = frame(lambda x, y: GREEN if x < 32 else WHITE, clear=WHITE)
    check(load(fetch(s, gif(half))), (GREEN, NONE, GREEN, NONE))
    check(load(fetch(s, gif(frame(RED), half))), (RED,) * 4, (GREEN, RED, GREEN, RED))
    # the canvas is larger than the only frame
    check(load(fetch(s, gif(frame(BLUE, (32, 0, 32, 64))))), (NONE, BLUE, NONE, BLUE))
    data = gif(frame(lambda x, y: RED if y < 32 else BLUE, interlace=True))
    out = load(fetch(s, data)).convert("RGB")
    assert [near(out.getpixel((20, y)) + (255,), RED if y < 32 else BLUE)
            for y in range(64) if y not in (31, 32)] == [True] * 62


def test_times_and_loops(stack):
    s = stack(ON)
    delays = [0, 1, 2, 10, 500]
    data = [frame(i % 4, delay=d) for i, d in enumerate(delays)]
    # Pillow, too, says how many rounds; without the extension it is one
    for n, want in ((None, 1), (0, 0), (1, 2), (7, 8), (65535, 65535)):
        im = load(fetch(s, gif(*data, loops=n)))
        assert im.info["loop"] == want, n
        assert [d for _, d in frames(im)] == [100, 100, 20, 100, 5000]
    assert load(fetch(s, gif(*data, loops=0, late_loops=True))).info["loop"] == 0
    assert load(fetch(s, gif(*data, end=b""))).n_frames == 5
    assert load(fetch(s, gif(*data) + b"trailing bytes")).n_frames == 5


BIG = [frame(i % 4) for i in range(30)]
LEFT_ALONE = {
    "cut in a frame": gif(*BIG)[:-3000],
    "cut in the data": gif(frame(RED), frame(GREEN, stop=2000)),
    "header only": gif(end=b"")[:13] + b"\0" * 200,
    "no frames": gif(),
    "damaged": gif(frame(RED), b"\x55" * 500),
    "beyond the canvas": gif(frame(RED), frame(GREEN, (32, 32, 64, 64))),
    "empty frame": gif(frame(RED), frame(GREEN, (0, 0, 0, 9))),
    "no canvas": gif(frame(RED), size=(0, 0)),
    "huge canvas": gif(frame(RED), size=(65535, 65535)),
    "no palette": (lambda d: d[:10] + b"\0" + d[11:13] + d[13 + 384:])(gif(frame(RED))),
}


@pytest.mark.parametrize("name", LEFT_ALONE)
def test_left_alone(stack, name):
    s = stack(ON)
    for _ in range(2):
        r = fetch(s, LEFT_ALONE[name])
        assert r.complete and r.body == LEFT_ALONE[name] and r["content-type"] == "image/gif"


def test_any_byte_damaged(stack):
    """nothing in a file may crash it; the sanitizers watch in the asan build"""
    import random
    s, rnd = stack(ON), random.Random(1)
    good = gif(frame(RED), frame(GREEN, (0, 0, 32, 64), dispose=2), frame(BLUE, (8, 8, 9, 9), dispose=3, interlace=True),
               loops=3)
    for i in range(150):
        bad = bytearray(good)
        for _ in range(rnd.choice((1, 1, 4))):
            # the structure, more often than the pixels
            at = rnd.randrange(len(bad)) if i % 3 == 0 else rnd.choice((rnd.randrange(13), 397 + rnd.randrange(50)))
            bad[at] = rnd.randrange(256)
        r = fetch(s, bytes(bad))
        assert r.complete and (r["content-type"] == "image/webp" or r.body == bad)


def test_options(stack):
    data = gif(*BIG)
    pixels = 30 * 64 * 64
    for opt, yes in (("", 1), ("webp-gif off", 0), (f"webp-gif-max-pixels {pixels}", 1),
                     (f"webp-gif-max-pixels {pixels - 1}", 0), ("webp-max-pixels 4095", 0)):
        s = stack(f"{ON}\n{opt}")
        r = fetch(s, data)
        assert (r["content-type"] == "image/webp") == bool(yes), opt
        assert yes or r.body == data
        # "off" goes for the content, too, whatever the server calls it
        s.page("/p", data, "image/png")
        assert (s.get("/p", Accept=WEBP)["content-type"] == "image/webp") == bool(yes), opt
    code, out = stack(f"{ON}\nwebp-gif-max-pixels 0", start=False).check()
    assert code and "webp-gif-max-pixels" in out


def test_too_slow_is_remembered(stack):
    """or each request would keep a worker busy until the timeout"""
    d = photo(picture(900, 700))
    qs = [ImageChops.offset(d, 31 * i, 17 * i).quantize(64) for i in range(12)]
    b = io.BytesIO()
    qs[0].save(b, "GIF", save_all=True, append_images=qs[1:], duration=50)
    s = stack(f"{ON}\nwebp-timeout 400ms\nwebp-method 6")
    took = []
    for i in range(2):
        t = time.monotonic()
        assert fetch(s, b.getvalue()).body == b.getvalue()
        took.append(time.monotonic() - t)
        time.sleep(4 if not i else 0)       # until the worker has noticed
    assert took[0] >= 0.4 and took[1] < 0.3, took


def movie(n, step=0, size=(480, 270)):
    """noisy, so that it takes a while"""
    d = photo(picture(*size))
    qs = [ImageChops.offset(d, 31 * i + step, 17 * i).quantize(64) for i in range(n)]
    b = io.BytesIO()
    qs[0].save(b, "GIF", save_all=True, append_images=qs[1:], duration=50)
    return b.getvalue()


def noisy(w, h):
    im, tile = Image.new("L", (w, h)), Image.effect_noise((250, 250), 60)
    for x in range(0, w, 250):
        for y in range(0, h, 250):
            im.paste(tile, (x, y))
    return im


def took(s, uri):
    t = time.monotonic()
    r = s.get(uri, Accept=WEBP)
    return r, time.monotonic() - t


def test_waiting_is_not_held_against_it(stack):
    """one that ran out of time in the queue is converted for the next request"""
    one = "tune.recode.webp-threads 1"
    first, second = movie(15), movie(20, 5)
    s = stack(ON + "\nwebp-timeout 25s", glob=one)
    s.page("/b", second, "image/gif")
    r, alone = took(s, "/b")
    load(r)
    s = stack(f"{ON}\nwebp-timeout {int(alone * 1600)}ms", glob=one)
    s.page("/a", first, "image/gif")
    s.page("/b", second, "image/gif")
    t = threading.Thread(target=s.get, args=("/a",), kwargs={"Accept": WEBP})
    t.start()
    time.sleep(alone / 20)
    r = s.get("/b", Accept=WEBP)
    t.join()
    assert r.complete and (r.body == second or load(r))
    time.sleep(alone)
    r, again = took(s, "/b")
    load(r)
    assert again < alone / 2


def test_damage_is_remembered(stack):
    """it may show at the end only, when all the work is done"""
    data = movie(15)
    data = data[:-1] + b"\x2c" + struct.pack("<HHHHB", 0, 0, 480, 270, 0) + b"\x07\x03\x80\x01\x81\0;"
    s = stack(ON + "\nwebp-timeout 25s")
    s.page("/g", data, "image/gif")
    (r, first), (again, second) = took(s, "/g"), took(s, "/g")
    assert r.body == again.body == data and second < first / 4


def test_large_canvas(stack):
    """a file of some kB can have one that takes much memory and time"""
    s = stack(ON + "\nwebp-timeout 25s", glob="tune.recode.webp-threads 1")

    def peak():
        return int(next(x for x in open(f"/proc/{s.proc.pid}/status") if "VmHWM" in x).split()[1]) >> 10
    still = noisy(2500, 1700)
    assert load(fetch(s, save(still, "GIF"))).size == still.size
    two = save(still, "GIF", save_all=True, append_images=[ImageChops.offset(still, 9)])
    assert fetch(s, two).body == two
    # a few kB that make 16 million pixels; it may well be larger as WebP
    before, flat = peak(), save(Image.new("L", (4000, 4000)), "GIF")
    assert len(flat) < 20000 and fetch(s, flat).complete
    if SLOW == 1:       # the sanitizer keeps freed memory
        assert peak() - before < 250


@pytest.mark.parametrize("kw", [{}, {"transparency": 128}], ids=["opaque", "holes"])
def test_timeout_stops_the_work(stack, kw):
    s = stack(ON + "\nwebp-timeout 300ms\nwebp-method 6", glob="tune.recode.webp-threads 1")
    s.page("/s", save(picture()), "image/jpeg")
    data = save(noisy(4000, 4000).point(lambda v: v & 0xe0 if not kw else v & 0x80).convert("P"), "GIF", **kw)
    assert fetch(s, data).body == data
    t = time.monotonic()
    wait_for(lambda: s.get("/s", Accept=WEBP)["content-type"] == "image/webp", 20)
    assert time.monotonic() - t < 1 * SLOW


@pytest.mark.skipif(SLOW > 1, reason="the sanitizer keeps freed memory")
def test_failures_do_not_leak(stack):
    s = stack(ON, glob="tune.recode.webp-cache 0")

    def held():
        return int(next(x for x in open(f"/proc/{s.proc.pid}/status") if "VmRSS" in x).split()[1]) << 10
    jpeg = save(photo(picture(1600, 1200)))[:-2000]
    s.page("/j", jpeg, "image/jpeg")
    s.page("/g", gif(*[frame(i % 4, (0, 0, 256, 256)) for i in range(16)], size=(256, 256))[:-3000], "image/gif")
    for uri in ("/j", "/g"):
        for _ in range(8):
            r = s.get(uri, Accept=WEBP)
        before = held()
        for _ in range(40):
            assert s.get(uri, Accept=WEBP).body == r.body
        assert held() - before < 10 * len(r.body), uri
