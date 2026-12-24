import io
import struct
import threading
import time
import zlib

import pytest
from PIL import Image, ImageChops, ImageCms, ImageDraw

from lab import SLOW, Client, text, wait_for

WEBP = "image/avif,image/webp,*/*;q=0.8"
ON = "webp on\nwebp-min-length 100"


def picture(w=640, h=480, mode="RGB"):
    im = Image.new(mode, (w, h), "white")
    d = ImageDraw.Draw(im)
    for i in range(0, w, 8):
        d.line((i, 0, w - i, h), fill=(i * 7 % 256, i * 3 % 256, 90) if mode[:3] == "RGB" else i % 256, width=3)
    d.rectangle((0, 0, w // 4, h // 4), fill=(255, 0, 0) if mode[:3] == "RGB" else 0)
    return im


def photo(im):
    grain = Image.effect_noise(im.size, 25)
    rgb = Image.merge("RGB", [ImageChops.add(b, grain, 1, -128) for b in im.convert("RGB").split()])
    if im.mode == "RGBA":
        rgb.putalpha(im.getchannel("A"))
    return rgb


def save(im, fmt="JPEG", **kw):
    b = io.BytesIO()
    im.save(b, fmt, **({"quality": 95} if fmt == "JPEG" else {}), **kw)
    return b.getvalue()


def load(r):
    assert r.status == 200 and r.complete and r["content-type"] == "image/webp"
    assert r.body[:4] == b"RIFF" and int(r["content-length"]) == len(r.body)
    im = Image.open(io.BytesIO(r.body))
    im.load()
    return im


def alike(a, b, tolerance=25):
    a, b = a.convert("RGB").resize((16, 16)), b.convert("RGB").resize((16, 16))
    return all(abs(x - y) <= tolerance for p, q in zip(a.getdata(), b.getdata()) for x, y in zip(p, q))


@pytest.mark.parametrize("fmt,kw,mode", [
    ("JPEG", {}, "length"), ("JPEG", {"progressive": True}, "chunked"), ("PNG", {}, "length"), ("PNG", {}, "chunked")])
def test_convert(stack, fmt, kw, mode):
    s = stack(ON)
    im = photo(picture(1600, 1200))
    data = save(im, fmt, **kw)
    assert len(data) > 40000        # several times HAProxy's buffer
    s.page("/i", data, f"image/{fmt.lower()}", mode=mode, headers=['ETag: "e"', "Accept-Ranges: bytes"])
    c = Client(s.port)
    for _ in range(2):              # the second one comes from the cache
        c.send("/i", Accept=WEBP)
        r = c.recv()
        out = load(r)
        assert out.size == im.size and alike(out, im) and len(r.body) < len(data)
        assert r["vary"] == "Accept" and r["etag"] == 'W/"e"' and r["accept-ranges"] is None
    c.send("/i", Accept="image/png,image/*;q=0.8,*/*;q=0.5")
    r = c.recv()
    assert r.body == data and r["content-type"] == f"image/{fmt.lower()}"
    assert r["vary"] == "Accept" and r["etag"] == '"e"'
    log = wait_for(lambda: len(s.logs()) >= 3 and s.logs())
    assert log[0][2].split()[:2] == ["webp", str(len(data))] and log[0][2] == log[1][2]


def test_accept(stack):
    s = stack(ON)
    s.page("/i", save(picture()), "image/jpeg")
    for a, yes in [("image/webp", 1), ("IMAGE/WEBP;q=0.1", 1), ("image/webp;q=0", 0), ("*/*", 0), ("image/webpx", 0)]:
        assert (s.get("/i", Accept=a)["content-type"] == "image/webp") == bool(yes), a
    assert s.get("/i")["content-type"] == "image/jpeg"


@pytest.mark.parametrize("turn", range(1, 9))
def test_orientation(stack, turn):
    """phones save photos sideways and note it in the EXIF data"""
    from PIL import ImageOps
    im = picture(600, 400)
    ex = Image.Exif()
    ex[0x0112] = turn
    data = save(im, exif=ex)
    want = ImageOps.exif_transpose(Image.open(io.BytesIO(data)))
    s = stack(ON)
    s.page("/i", data, "image/jpeg")
    got = load(s.get("/i", Accept=WEBP))
    assert got.size == want.size and alike(got, want)


def test_alpha_profile_and_grey(stack):
    s = stack(ON)
    im = picture(mode="RGBA")
    im.putalpha(Image.linear_gradient("L").resize(im.size))
    im = photo(im)
    s.page("/a", save(im, "PNG"), "image/png")
    got = load(s.get("/a", Accept=WEBP))
    assert got.mode == "RGBA" and abs(got.getpixel((5, 470))[3] - im.getpixel((5, 470))[3]) < 4
    icc = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
    for fmt in ("JPEG", "PNG"):
        s.page("/p", save(photo(picture()), fmt, icc_profile=icc), f"image/{fmt.lower()}")
        assert load(s.get("/p", Accept=WEBP)).info["icc_profile"] == icc
    s.page("/g", save(picture(mode="L")), "image/jpeg")
    assert load(s.get("/g", Accept=WEBP)).size == (640, 480)
    s.page("/pal", save(photo(picture()).quantize(256), "PNG"), "image/png")
    assert alike(load(s.get("/pal", Accept=WEBP)), picture())


def test_lossless_png(stack):
    s = stack(ON + "\nwebp-png-lossless on")
    im = picture()
    s.page("/i", save(im, "PNG", compress_level=0), "image/png")
    assert load(s.get("/i", Accept=WEBP)).convert("RGB").tobytes() == im.tobytes()


def test_quality(stack):
    sizes = []
    for q in (10, 90):
        s = stack(f"{ON}\nwebp-quality {q}")
        s.page("/i", save(picture()), "image/jpeg")
        r = s.get("/i", Accept=WEBP)
        load(r)
        sizes.append(len(r.body))
    assert sizes[0] < sizes[1]


def cases():
    ok = save(picture())
    apng = io.BytesIO()
    picture().save(apng, "PNG", save_all=True, append_images=[picture(mode="RGB").rotate(90)])
    exif_bad = ok[:2] + b"\xff\xe1\x00\x18Exif\0\0II*\0\xff\xff\xff\x7f" + b"\0" * 8 + ok[2:]
    return {
        "cut jpeg": ("image/jpeg", ok[:len(ok) // 2]),
        "cut png": ("image/png", save(picture(), "PNG")[:-3000]),
        "text": ("image/jpeg", text(5000)),
        "header only": ("image/png", b"\x89PNG\r\n\x1a\n" + b"\0" * 200),
        "animated": ("image/png", apng.getvalue()),
        "cmyk": ("image/jpeg", save(picture().convert("CMYK"))),
        "larger as webp": ("image/jpeg", save(picture(), "WEBP", quality=1) and
                           (lambda b: (picture().save(b, "JPEG", quality=1), b.getvalue())[1])(io.BytesIO())),
        "too many pixels": ("image/png", save(Image.new("RGB", (5000, 5000)), "PNG")),
        "encoded": ("image/jpeg", ok, ["Content-Encoding: gzip"]),
        "no-transform": ("image/jpeg", ok, ["Cache-Control: no-transform"]),
        "bad exif": ("image/jpeg", exif_bad),
        "tiny": ("image/jpeg", ok[:99]),
    }


@pytest.mark.parametrize("name", ["cut jpeg", "cut png", "text", "header only", "animated", "cmyk", "larger as webp",
                                  "too many pixels", "encoded", "no-transform", "bad exif", "tiny"])
def test_left_alone(stack, name):
    ctype, data, *hdrs = cases()[name]
    s = stack(ON)
    for mode in ("length", "chunked"):
        s.page("/i", data, ctype, mode=mode, headers=hdrs[0] if hdrs else [])
        for _ in range(2):
            r = s.get("/i", Accept=WEBP)
            assert r.complete
            if name == "bad exif":
                load(r)
            else:
                assert r.body == data and r["content-type"] == ctype


def test_limits(stack):
    data = save(picture(1600, 1200))
    s = stack(ON + "\nwebp-max-length 50k")
    for mode in ("length", "chunked", "trailers"):
        s.page("/i", data, "image/jpeg", mode=mode)
        r = s.get("/i", Accept=WEBP)
        assert r.complete and r.body == data and r["content-type"] == "image/jpeg"
        assert r.trailers == (["x-sum: 42"] if mode == "trailers" else [])
    s = stack(ON + "\nwebp-timeout 1ms", glob="tune.recode.webp-threads 1\ntune.recode.webp-cache 0")
    s.page("/i", data, "image/jpeg")
    r = s.get("/i", Accept=WEBP)
    assert r.body == data
    s = stack(ON)
    s.page("/i", data, "image/jpeg", status=404)
    assert s.get("/i", Accept=WEBP).body == data
    s.page("/i", data, "image/jpeg")
    assert s.get("/i", Accept=WEBP, method="HEAD")["content-type"] == "image/jpeg"


@pytest.mark.parametrize("mode", ["short", "stall"])
def test_server_breaks_off(stack, mode):
    s = stack(ON, be="timeout server 1s")
    s.page("/i", save(picture(1600, 1200)), "image/jpeg", mode=mode)
    r = s.get("/i", Accept=WEBP)
    assert r is None or r.status in (502, 504) or not r.complete


def test_http10_and_close(stack):
    s = stack(ON)
    data = save(picture())
    s.page("/i", data, "image/jpeg")
    r = s.get("/i", Accept=WEBP, version="1.0")
    assert load(r)
    s.page("/c", data, "image/jpeg", mode="close")
    assert s.get("/c", Accept=WEBP).body == data


def test_with_compression(stack):
    s = stack(ON + "\nzstd on\nbrotli on", fe="filter recode web\nfilter compression\ncompression algo gzip")
    s.page("/i", save(picture()), "image/jpeg")
    s.page("/t", text(9999))
    r = s.get("/i", "gzip, br, zstd", Accept=WEBP)
    assert s.get("/t", "gzip, br, zstd", Accept=WEBP)["content-encoding"] == "zstd"
    assert r["content-type"] == "image/webp"


def test_crowd_and_aborts(stack):
    """more at once than there are places, clients that leave, other traffic"""
    s = stack(ON + "\nbrotli on", threads=4, glob="tune.recode.webp-queue 6\ntune.recode.webp-cache 200k")
    pics = [save(picture(500 + 20 * i, 400)) for i in range(10)]
    for i, p in enumerate(pics):
        s.page(f"/{i}", p, "image/jpeg", mode="chunked" if i % 2 else "length")
    s.page("/t", text(100000))
    errs, kinds = [], set()

    def go(k):
        for i in range(24 // SLOW):
            u = (i * 3 + k) % 10
            c = Client(s.port)
            c.send(f"/{u}", Accept=WEBP)
            if (i + k) % 4 == 0:
                time.sleep(0.003 * (k % 5))
                c.close()
                continue
            r = c.recv()
            c.close()
            if not r or not r.complete:
                errs.append((k, i, "incomplete"))
            elif r["content-type"] == "image/webp":
                load(r)
                kinds.add("webp")
            elif r.body != pics[u]:
                errs.append((k, i, "damaged"))
            else:
                kinds.add("jpeg")
    ts = [threading.Thread(target=go, args=(k,)) for k in range(16)]
    [t.start() for t in ts]
    for _ in range(20):
        assert s.get("/t", "br").plain() == text(100000)
    [t.join() for t in ts]
    assert not errs and kinds == {"webp", "jpeg"}


def test_other_traffic_does_not_wait(stack):
    """conversions run beside HAProxy's only thread, not on it"""
    s = stack(ON + "\nwebp-method 6", threads=1, glob="tune.recode.webp-cache 0")
    s.page("/i", save(picture(3000, 2500)), "image/jpeg")
    s.page("/t", b"quick")
    took, res = [], []

    def one():
        t = time.monotonic()
        res.append(s.get("/i", Accept=WEBP))
        took.append(time.monotonic() - t)
    ts = [threading.Thread(target=one) for _ in range(2)]
    [t.start() for t in ts]
    worst, n = 0, 0
    while any(t.is_alive() for t in ts):
        t = time.monotonic()
        assert s.get("/t").body == b"quick"
        worst, n = max(worst, time.monotonic() - t), n + 1
        time.sleep(0.005)
    print(f"conversion {min(took):.3f}s, worst other request {worst:.3f}s of {n}")
    assert n > 5 and worst < min(took) / 2


def with_chunks(png, *chunks, at=33):
    """<png> with more chunks, right after its header"""
    return png[:at] + b"".join(struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
                               for t, d in chunks) + png[at:]


GAMMA = b"gAMA", struct.pack(">I", 45455)
SRGB = b"sRGB", b"\0"
PRIMARIES = b"cHRM", struct.pack(">8I", 31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000)
WIDE = b"cHRM", struct.pack(">8I", 31270, 32900, 68000, 32000, 26500, 69000, 15000, 6000)
LINEAR = b"gAMA", struct.pack(">I", 100000)


def turned(n, order=">"):
    return b"eXIf", (b"MM\0*" if order == ">" else b"II*\0") + struct.pack(
        order + "IHHHIHHI", 8, 1, 0x112, 3, 1, n, 0, 0)


@pytest.mark.parametrize("chunks,yes", [
    ([GAMMA], 1), ([PRIMARIES, GAMMA], 1), ([(b"gAMA", struct.pack(">I", 45000))], 1), ([SRGB, LINEAR, WIDE], 1),
    ([turned(1)], 1), ([(b"cICP", bytes([1, 13, 0, 1]))], 1), ([(b"eXIf", b"MM")], 1),
    ([LINEAR], 0), ([WIDE, GAMMA], 0), ([(b"cICP", bytes([9, 16, 0, 1]))], 0), ([turned(6)], 0), ([turned(3, "<")], 0),
], ids=str)
def test_png_colours_and_turn(stack, chunks, yes):
    """what WebP cannot say, or browsers do not agree on, stays a PNG"""
    s = stack(ON)
    data = with_chunks(save(photo(picture()), "PNG"), *chunks)
    s.page("/i", data, "image/png")
    r = s.get("/i", Accept=WEBP)
    assert load(r) if yes else r.body == data and r["content-type"] == "image/png"


def test_png_turn_after_the_pixels(stack):
    s = stack(ON)
    data = save(photo(picture()), "PNG")
    data = with_chunks(data, turned(8), at=len(data) - 12)
    s.page("/i", data, "image/png")
    assert s.get("/i", Accept=WEBP).body == data


@pytest.mark.parametrize("cache", ["32m", "0"])
def test_slow_reader_keeps_no_place(stack, cache):
    s = stack(ON, glob=f"tune.recode.webp-queue 1\ntune.recode.webp-cache {cache}")
    s.page("/b", save(photo(picture(2600, 2000))), "image/jpeg")
    s.page("/bad", save(photo(picture(2600, 2000)))[:-2000], "image/jpeg")
    s.page("/s", save(picture()), "image/jpeg")
    slow = []
    for uri in ("/b", "/bad"):
        slow.append(Client(s.port, rcvbuf=4096))
        slow[-1].send(uri, Accept=WEBP)
        assert slow[-1].head()[0] == 200        # so it is being sent
        load(s.get("/s", Accept=WEBP))
    [c.close() for c in slow]


def test_memory_limit(stack):
    """also that what was held is given back, whatever became of it"""
    s = stack(ON, glob="tune.recode.webp-memory 2m\ntune.recode.webp-cache 300k")
    small, big = save(picture()), save(photo(picture(2600, 2000)))[:-2000]
    s.page("/s", small, "image/jpeg")
    s.page("/bad", big, "image/jpeg")
    c = Client(s.port, rcvbuf=4096)
    c.send("/bad", Accept=WEBP)
    c.head()
    assert s.get("/s", Accept=WEBP).body == small
    c.close()
    wait_for(lambda: s.get("/s", Accept=WEBP)["content-type"] == "image/webp")
    for i in range(12):         # more than the cache takes
        s.page(f"/{i}", save(picture(500 + 20 * i, 400)), "image/jpeg", mode="chunked" if i % 2 else "length")

    def go(k):
        for i in range(24 // SLOW):
            c = Client(s.port)
            c.send(f"/{(i + k) % 12}" if i % 5 else "/bad", Accept=WEBP)
            if i % 3:
                c.recv()
            c.close()
    ts = [threading.Thread(target=go, args=(k,)) for k in range(8)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    s.page("/new", save(picture(333, 222)), "image/jpeg")
    wait_for(lambda: s.get("/new", Accept=WEBP)["content-type"] == "image/webp")


@pytest.mark.skipif(SLOW > 1, reason="the sanitizer keeps freed memory")
def test_images_are_held_once(stack):
    n, data = 6, save(photo(picture(3600, 2800)))
    s = stack(ON + "\nwebp-timeout 2s\nwebp-method 6", glob="tune.recode.webp-threads 1\ntune.recode.webp-cache 0")

    def held():
        return int(next(x for x in open(f"/proc/{s.proc.pid}/status") if "VmRSS" in x).split()[1]) << 10
    s.page("/i", data, "image/jpeg")
    before, most = held(), 0
    ts = [threading.Thread(target=s.get, args=("/i",), kwargs={"Accept": WEBP}) for _ in range(n)]
    [t.start() for t in ts]
    while any(t.is_alive() for t in ts):
        most = max(most, held())
        time.sleep(0.02)
    # the one being converted takes some 60 MB itself
    assert most - before < 1.3 * n * len(data) + 70e6, (most - before, n * len(data))


@pytest.mark.parametrize("mode,small", [("length", 0), ("chunked", 0), ("length", 1), ("chunked", 1)])
def test_no_room_beside_headers(stack, mode, small):
    """headers that fill the buffer, where they wait for the image: it must not
    wait for ever for what cannot come in"""
    # rules may use the space that is kept free for them
    fill = "\n".join(f"http-response set-header x-fill{i} %[str({'f' * 200})]" for i in range(4))
    s = stack(ON, fe=f"filter recode web\nhttp-request set-var(txn.want) req.hdr(x-want)\n{fill}\n"
              "http-response set-header x-last %[var(txn.want)]",
              glob="tune.bufsize 16384\ntune.maxrewrite 1024")
    data = save(Image.linear_gradient("L").resize((40, 40)) if small else photo(picture()), "PNG")
    s.page("/i", data, "image/png", mode=mode, headers=["X-Pad: " + "p" * 14900])
    got = []
    for n in range(0, 420, 5):
        r = s.get("/i", Accept=WEBP, X_Want="w" * (n + 1))
        assert r and r.complete
        got.append(r["content-type"] if r.status == 200 else r.status)
        assert got[-1] != "image/png" or r.body == data
    # 500: what HAProxy itself says when the rules' headers do not fit
    assert (small or "image/png" in got) and set(got) <= {"image/webp", "image/png", 500}, got


def ask(s, uri):
    c = Client(s.port)
    c.send(uri, Accept=WEBP)
    return c


@pytest.mark.parametrize("cache", ["32m", "0"])
def test_same_image_is_converted_once(stack, cache):
    """those that come while it is on its way wait for it, and take no place"""
    s = stack(ON + "\nwebp-method 6\nwebp-timeout 20s", glob="tune.recode.webp-threads 1\n"
              f"tune.recode.webp-queue 3\ntune.recode.webp-cache {cache}")
    s.page("/first", save(photo(picture(3000, 2200))), "image/jpeg")
    s.page("/i", save(photo(picture())), "image/jpeg")
    s.page("/j", save(photo(picture())), "image/jpeg")
    first = ask(s, "/first")            # keeps the worker busy
    time.sleep(0.3)
    crowd = []
    for _ in range(10):
        crowd.append(ask(s, "/i"))
        time.sleep(0.05)                # the third place is for one at a time
    assert s.kill(*crowd[:3], crowd[5]) == 4       # also the one that began it
    got = [c.recv() for c in crowd[3:5] + crowd[6:]]
    assert len({load(r).tobytes() for r in got}) == 1
    load(first.recv())
    load(s.get("/j", Accept=WEBP))


def test_all_leave(stack):
    """nobody is left to wait: neither the worker nor the places are kept"""
    s = stack(ON + "\nwebp-method 6\nwebp-timeout 20s",
              glob="tune.recode.webp-threads 1\ntune.recode.webp-queue 3")
    s.page("/first", save(photo(picture(3600, 2800))), "image/jpeg")
    for i, uri in enumerate(("/i", "/k", "/j")):
        s.page(uri, save(picture(400 + i, 300)), "image/jpeg")
    crowd = []
    for uri in ("/first", "/first", "/i", "/i", "/k"):
        crowd.append(ask(s, uri))
        time.sleep(0.3 if uri == "/first" else 0.1)
    assert s.get("/j", Accept=WEBP)["content-type"] == "image/jpeg"     # all places taken
    assert s.kill(*crowd[2:]) == 3
    j = ask(s, "/j")
    time.sleep(0.1)
    t = time.monotonic()
    assert s.kill(*crowd[:2]) == 2     # the worker stops, and comes to that one
    load(j.recv())
    assert time.monotonic() - t < 0.5 * SLOW


def test_each_waits_for_its_own_timeout(stack):
    a, b = (save(photo(picture(2400, 1800))) for _ in range(2))
    glob = "tune.recode.webp-threads 1"
    s = stack(ON + "\nwebp-method 6\nwebp-timeout 30s", glob=glob)
    s.page("/b", b, "image/jpeg")
    t = time.monotonic()
    load(s.get("/b", Accept=WEBP))
    d = time.monotonic() - t
    s = stack(ON + f"\nwebp-method 6\nwebp-timeout {int(1600 * d)}ms", glob=glob)
    s.page("/a", a, "image/jpeg")
    s.page("/b", b, "image/jpeg")
    one = ask(s, "/a")                  # until d
    time.sleep(0.05 * d)
    two = ask(s, "/b")                  # from d to 2d, but this one waits until 1.65d only
    time.sleep(1.15 * d)
    three = ask(s, "/b")                # and this one until 2.8d
    load(one.recv())
    r = two.recv()
    assert r.body == b or load(r)       # if the machine was slower at first
    load(three.recv())


@pytest.mark.parametrize("cache", ["32m", "0"])
def test_crowd_on_few_images(stack, cache):
    s = stack(ON + "\nwebp-timeout 150ms", threads=4, glob=f"tune.recode.webp-queue 5\ntune.recode.webp-cache {cache}")
    pics = [save(photo(picture(700 + 50 * i, 500))) for i in range(3)] + [save(picture())[:-3000]]
    for i, p in enumerate(pics):
        s.page(f"/{i}", p, "image/jpeg", mode="chunked" if i % 2 else "length")
    errs = []

    def go(k):
        for i in range(40 // SLOW):
            u = (i + k // 6) % 4
            c = ask(s, f"/{u}")
            if (i * 7 + k) % 3 == 0:
                time.sleep(0.004 * ((i + k) % 9))
                c.close()
                continue
            r = c.recv()
            c.close()
            if not r or not r.complete or r.status != 200:
                errs.append((k, i, "incomplete"))
            elif r["content-type"] == "image/webp":
                load(r)
            elif r.body != pics[u]:
                errs.append((k, i, "damaged"))
    ts = [threading.Thread(target=go, args=(k,)) for k in range(24)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    assert not errs, errs[:5]
    s.page("/new", save(picture(300, 200)), "image/jpeg")
    wait_for(lambda: s.get("/new", Accept=WEBP)["content-type"] == "image/webp")
