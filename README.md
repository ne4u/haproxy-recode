# haproxy-recode

[![tests](https://github.com/ne4u/haproxy-recode/actions/workflows/tests.yml/badge.svg)](https://github.com/ne4u/haproxy-recode/actions/workflows/tests.yml)

**zstd, brotli and WebP for HAProxy.** An addon that makes responses smaller on
their way to the client:

- **Compresses text on the fly** with zstd and brotli. HAProxy itself only has
  gzip and deflate, which can go on serving the clients that take neither.
- **Converts images to WebP on the fly**: JPEG, PNG and GIF, animated GIFs
  included, for clients that accept it. URLs do not change.
- **Serves precompressed files** (`.zst`, `.br`) from memory, without asking the
  server.

It is a filter written in C and compiled into HAProxy, because HAProxy has no
loadable modules. There is no agent or other process to run.

```haproxy
recode-profile web
    zstd on
    brotli on
    types text/css text/javascript application/json image/svg+xml
    webp on

frontend fe
    bind :8080
    filter recode web
```

**Contents:** [What it saves](#what-it-saves) ·
[Requirements](#requirements) · [Build](#build) ·
[Configuration](#configuration) · [Reference](#reference) ·
[Logs and statistics](#logs-and-statistics) · [How it behaves](#how-it-behaves) ·
[Sizing and tuning](#sizing-and-tuning) · [Limitations](#limitations) ·
[Development](#development) · [License](#license)

## What it saves

Measured with the configurations in [`examples/`](examples). These are sample
files, so try your own; the ratio depends on the content.

| response | original | gzip (HAProxy) | zstd 3 | brotli 5 |
| --- | --- | --- | --- | --- |
| 1.8 MB of text (HAProxy's manual) | 1,810,474 | 647,164 | 446,709 | 407,796 |
| 285 kB of generated JSON | 285,464 | 83,488 | 48,426 | 47,177 |

| image, generated | original | WebP, quality 78 |
| --- | --- | --- |
| JPEG, 1600 × 1067 | 216,727 | 55,486 |
| PNG, 1280 × 800, text | 133,120 | 31,080 (lossless) |
| GIF, 320 × 240, 20 frames | 10,899 | 5,888 (animated) |

If you come from nginx, this covers the ground of three modules:

| nginx module | here |
| --- | --- |
| [zstd-nginx-module](https://github.com/GetPageSpeed/zstd-nginx-module) | zstd on the fly, and precompressed `.zst` files |
| [ngx_brotli](https://github.com/GetPageSpeed/ngx_brotli) | brotli on the fly, and precompressed `.br` files |
| [ngx_webp](https://github.com/dvershinin/ngx_webp) | JPEG and PNG, here GIF too, sent as WebP |

## Requirements

- **HAProxy 3.5.** Tested with 3.5.2. Versions 3.4 and older lack interfaces it
  needs and do not compile. The 3.6 development versions are not supported yet.
  HAProxy's internal interfaces change between versions, so expect to need a
  matching version of the addon.
- **Linux with glibc.** Alpine (musl) does not work yet: it lacks
  `pthread_attr_setaffinity_np`.
- **Libraries**, with their development files to compile: brotli (encoder), zstd,
  libwebp with libwebpmux, libjpeg-turbo, libpng and giflib.

These steps were checked on Debian 13, Ubuntu 24.04 and AlmaLinux 9.

## Build

### 1. Install the compiler and the libraries

Debian and Ubuntu:

```sh
sudo apt-get install gcc make curl git libssl-dev libpcre2-dev \
    libbrotli-dev libzstd-dev libwebp-dev libjpeg-dev libpng-dev libgif-dev
```

AlmaLinux, Rocky Linux and others like RHEL 9:

```sh
sudo dnf install dnf-plugins-core
sudo dnf config-manager --set-enabled crb
sudo dnf install gcc make git openssl-devel pcre2-devel \
    brotli-devel libzstd-devel libwebp-devel libjpeg-turbo-devel libpng-devel giflib-devel
```

### 2. Compile HAProxy with the addon

Copy `addon/` into the HAProxy source tree as `recode/`, and add
`EXTRA_MAKE=recode` to the `make` options you normally use:

```sh
git clone https://github.com/ne4u/haproxy-recode.git
curl -fsSLO https://www.haproxy.org/download/3.5/src/haproxy-3.5.2.tar.gz
tar xzf haproxy-3.5.2.tar.gz
cp -R haproxy-recode/addon haproxy-3.5.2/recode
cd haproxy-3.5.2
make -j"$(nproc)" TARGET=linux-glibc USE_OPENSSL=1 USE_PCRE2=1 EXTRA_MAKE=recode
sudo make install       # to /usr/local/sbin/haproxy
```

HAProxy itself is not modified. For HTTP/3 add `USE_QUIC=1`, which needs OpenSSL
3.5 or later (Debian 13 has it, Ubuntu 24.04 does not).

If a package of your distribution already provides HAProxy, run `haproxy -vv`
first and take over its build options, so that nothing you rely on goes missing.

### 3. Check it

```console
$ haproxy -vv | grep recode
Built with the recode filter (zstd, brotli, WebP)
```

### Or build a container image

[`examples/Dockerfile`](examples/Dockerfile) makes a small Debian image with
HAProxy and the addon:

```sh
docker build -f examples/Dockerfile -t haproxy-recode .
docker run --rm -p 8080:8080 \
    -v "$PWD/haproxy.cfg:/etc/haproxy/haproxy.cfg:ro" haproxy-recode
```

## Configuration

Settings live in a `recode-profile` section. `filter recode <profile>` applies
one to a `frontend`, `listen` or `backend`. A profile that no filter or rule
names has no effect. Everything is off until it is turned on.

This one uses all the parts together:

```haproxy
global
    tune.recode.webp-threads 2      # threads that convert images
    tune.recode.webp-queue 64       # images in work; more pass unchanged
    tune.recode.webp-cache 32m      # converted images kept, 0 for none
    tune.recode.webp-memory 256m    # other images held; more pass unchanged

defaults
    mode http
    timeout connect 5s
    timeout client 30s
    timeout server 30s

recode-profile web
    zstd on
    brotli on
    types text/css text/javascript application/json image/svg+xml
    webp on

    zstd-static on
    brotli-static on
    static-root /srv/www

frontend fe
    bind :8080
    log stdout format raw local0
    log-format "%ci %ST %B %[var(txn.recode.algo)] %[var(txn.recode.ratio)]"

    filter recode web               # ahead of "filter compression"
    filter compression              # gzip for the others
    compression algo gzip
    compression type text/html text/css text/javascript application/json

    # as in an nginx "location": another profile, or none
    http-request set-var(txn.recode.profile) str(off) if { path_beg /raw/ }

    http-request serve-precompressed web if { path_beg /assets/ }
    default_backend app

backend app
    server a 127.0.0.1:8000
```

Check a configuration with `haproxy -c -f haproxy.cfg`.

### Examples

Complete files, ready to adapt:

| file | what it shows |
| --- | --- |
| [`examples/compression.cfg`](examples/compression.cfg) | zstd and brotli, gzip for the other clients, savings in the log |
| [`examples/webp.cfg`](examples/webp.cfg) | images as WebP, with other settings for some paths and none for others |
| [`examples/precompressed.cfg`](examples/precompressed.cfg) | files compressed at build time, the rest on the fly |

### Recipes

**Put `filter recode` before `filter compression`.** The other way around, gzip
wins for clients that accept both. Nothing is compressed twice in either order.

**Choose a profile per request.** `txn.recode.profile` replaces the filter's
profile. `off` turns the filter off for that request:

```haproxy
frontend fe
    filter recode web
    http-request set-var(txn.recode.profile) str(images) if { path_beg /photos/ }
    http-request set-var(txn.recode.profile) str(off)    if { path_beg /raw/ }
```

**Keep the server from compressing.** A response that is already encoded passes
unchanged. With `offload on` the filter removes `Accept-Encoding` from the
request, so that the server sends plain text and HAProxy does the work:

```haproxy
recode-profile web
    zstd on
    brotli on
    offload on
```

**Protect responses with secrets.** Compressing a page that holds both a secret,
such as a CSRF token, and text an attacker chooses can reveal the secret by its
size over TLS ([BREACH](https://en.wikipedia.org/wiki/BREACH)). That is true of
all HTTP compression. Set the profile to `off` for such pages, or have the server
send `Cache-Control: no-transform`.

**Use precompressed files.** Compress at build time, at the highest levels:

```sh
find /srv/www/assets -type f \( -name '*.js' -o -name '*.css' -o -name '*.svg' \) \
    -exec zstd -q -f -19 {} \; -exec brotli -f -q 11 {} \;
```

```haproxy
recode-profile web
    zstd-static on
    brotli-static on
    static-root /srv/www

frontend fe
    filter recode web       # adds "Vary" when the server has to answer instead
    http-request serve-precompressed web if { path_beg /assets/ }
```

`GET /assets/app.js` is then answered from `/srv/www/assets/app.js.br` or
`.zst`. The plain file still has to be available from the server, for clients
that accept neither. **The files are read at startup: reload HAProxy after a
change.**

## Reference

### `global` section

| keyword | default | |
| --- | --- | --- |
| `tune.recode.webp-threads <n>` | 2 | threads that convert images, 1 to 64, apart from HAProxy's own |
| `tune.recode.webp-queue <n>` | 64 | images in work at once; further ones pass unchanged |
| `tune.recode.webp-cache <size>` | 32m | converted images that are kept; 0 for none |
| `tune.recode.webp-memory <size>` | 256m | images held besides the cache; further ones pass unchanged |

### `recode-profile <name>` section

**Compression**

| keyword | default | in nginx |
| --- | --- | --- |
| `zstd on\|off` | off | `zstd` |
| `zstd-comp-level <n>` | 1 | `zstd_comp_level`; up to 22, negative ones are faster |
| `zstd-min-length <size>` | 20 | `zstd_min_length` |
| `zstd-types <mime>...` | text/html, application/wasm, text/wgsl | `zstd_types`; `*` for all |
| `zstd-dict-file <file>` | | `zstd_dict_file`; only for clients that have the same dictionary, which browsers do not. Needs level 19 or lower |
| `brotli on\|off` | off | `brotli` |
| `brotli-comp-level <n>` | 6 | `brotli_comp_level`; up to 11 |
| `brotli-window <size>` | 512k | `brotli_window`; a power of two |
| `brotli-min-length <size>` | 20 | `brotli_min_length` |
| `brotli-types <mime>...` | text/html | `brotli_types`; `*` for all |
| `types <mime>...` | | both lists at once |
| `prefer zstd\|brotli` | zstd | which one when the client likes both the same |
| `offload on\|off` | off | removes `Accept-Encoding` from the request |

`text/html` is always one of the types, as in nginx. `zstd_buffers` and
`brotli_buffers` have no counterpart: HAProxy has its own.

**Images**

| keyword | default | |
| --- | --- | --- |
| `webp on\|off` | off | |
| `webp-quality <0-100>` | 80 | |
| `webp-method <0-6>` | 4 | slower and smaller as it grows; 4 at most for transparent images above 4 million pixels |
| `webp-png-lossless on\|off` | off | PNG without any loss |
| `webp-gif on\|off` | on | GIF too, still and animated, when `webp` is on |
| `webp-min-length <size>` | 1k | smaller images pass unchanged |
| `webp-max-length <size>` | 10m | larger ones, too |
| `webp-max-pixels <n>` | 16000000 | width times height |
| `webp-gif-max-pixels <n>` | 32000000 | the same, times the number of frames |
| `webp-timeout <time>` | 5s | after which the original is sent |

**Precompressed files**

| keyword | default | in nginx |
| --- | --- | --- |
| `zstd-static on\|off\|always` | off | `zstd_static` |
| `brotli-static on\|off\|always` | off | `brotli_static` |
| `static-root <dir>` | | `root` |
| `static-max-size <size>` | 256m | all files together; more is an error at startup |
| `static-type <ext> <mime>` | the common ones | `types`; one extension per line |

`always` sends the file even to clients that did not say they accept it.

### Filter, rule and variables

| | |
| --- | --- |
| `filter recode <profile>` | in `frontend`, `listen` or `backend`, `mode http` only |
| `http-request serve-precompressed <profile> [if ...]` | answers with a precompressed file if there is one the client accepts; otherwise the request goes on |
| `txn.recode.profile` | set it in `http-request` to use another profile, or `off` |
| `txn.recode.algo` | `zstd`, `br` or `webp` |
| `txn.recode.in`, `txn.recode.out` | bytes before and after |
| `txn.recode.ratio` | the first divided by the second, such as `4.052` |

## Logs and statistics

`txn.recode.algo`, `.in`, `.out` and `.ratio` are set once the body has passed
(nginx has `$zstd_ratio` and `$brotli_ratio`). HAProxy writes a log line earlier
than that unless the format has something that waits for the end, such as `%B`.
`option httplog` has it.

```haproxy
log-format "%HM %HU %ST %B algo=%[var(txn.recode.algo)] in=%[var(txn.recode.in)] out=%[var(txn.recode.out)] ratio=%[var(txn.recode.ratio)]"
```

```text
GET /big.txt 200 1810660 algo=zstd in=1810474 out=446709 ratio=4.052
GET /big.txt 200 1810660 algo=- in=- out=- ratio=-
```

`%B` counts what came from the server. Compressed responses also count in
HAProxy's own compression statistics (`comp_in`, `comp_out`, `comp_rsp`).

To try it from a shell:

```console
$ curl -s -o /dev/null -D - -H 'Accept-Encoding: zstd' http://localhost:8080/users.json
HTTP/1.1 200 OK
content-type: application/json
vary: Accept-Encoding
content-encoding: zstd

$ curl -s -o /dev/null -D - -H 'Accept: image/webp' http://localhost:8080/photo.jpg
HTTP/1.1 200 OK
content-type: image/webp
content-length: 55486
vary: Accept
```

## How it behaves

**Which coding.** The client's q-values come first, then `prefer`.

**What is not compressed.** Responses with `Cache-Control: no-transform` or a
body that is already encoded, partial responses, gRPC under `*`, HTTP/1.0 clients and
servers, and any status other than 2xx, 403 and 404. HAProxy's `maxcompcpuusage`
applies to zstd and brotli too.

**Streaming.** Data is passed on as it comes, so server-sent events and other
slow responses are not held back.

**Caches and validators.** `Vary` gets `Accept-Encoding` or `Accept` where the
answer depends on it, a strong ETag becomes a weak one, and `Accept-Ranges` and
digests of the original bytes are removed.

**Images never hold up traffic.** They are converted on threads of their own.
When all is busy, or it takes longer than `webp-timeout`, the original goes out.
Requests for an image that is being converted wait for the same conversion, and
together take one place in the queue and one copy in memory. An image that
takes too long by itself, or is damaged, is not tried again for ten minutes, as
long as the cache holds that entry. Converted images are cached by content, since
HAProxy's own cache does not tell clients apart by `Accept`.

**Images that stay as they are.** When WebP would be larger, CMYK, animated PNG,
and whatever does not decode. The EXIF orientation is applied and the color
profile kept. A PNG that describes its colors in another way (`gAMA` or `cHRM`
other than sRGB's, `cICP`), or that is to be turned, stays as it is.

**Animated GIFs become animated WebP** with the same times and loops. Each frame
is made lossy or lossless, whichever is smaller. That takes a while: with the
defaults, files of many megabytes may run into `webp-timeout`. Animations of more
than 4 million pixels a frame stay as they are.

**Precompressed files** are held in memory, because HAProxy cannot read files
later without holding up traffic, nor at all in a chroot. Only `.zst` and `.br`
are looked at. A path without a match goes on to the server, and so does a client
that accepts neither. Ranges, `ETag`, `If-None-Match`, `If-Modified-Since` and
`HEAD` work. Each file answers to one spelling of its path, so that a rule on
`path` cannot be got round: `%XX` in capitals for what a URL cannot hold as it
is, such as a space, and nothing else escaped. Any other spelling goes on to the
server.

## Sizing and tuning

### Compression levels

Unlike images, zstd and brotli run on the threads that carry traffic, as gzip
does, so one call holds up everything else on that thread. For 2 MB of repetitive
text in pieces of 15 kB (`scripts/bench.py`, the same libraries from Python, on
an Apple silicon laptop, one run):

| | speed | longest single call |
| --- | --- | --- |
| zstd 1 | 533 MB/s | 0.3 ms |
| zstd 3 | 333 MB/s | 0.4 ms |
| zstd 19 | 17 MB/s | 12 ms |
| brotli 4 | 181 MB/s | 1.7 ms |
| brotli 6 | 41 MB/s | 3 ms |
| brotli 9 | 20 MB/s | 17 ms |
| brotli 11 | 2 MB/s | 421 ms |

zstd 1 to 3 and brotli 4 to 5 are good places to start. HAProxy warns at startup
about zstd above 15 and brotli above 9: keep those for precompressed files. One
call at zstd 22 took more than 100 ms on a small cloud machine.

### Memory

- **Precompressed files**: their size, up to `static-max-size` per profile.
- **Converted images**: up to `tune.recode.webp-cache`.
- **Images in work or on their way out**: about `tune.recode.webp-memory`. New
  ones pass unchanged while it is used up.
- **Decoding and encoding**, which no setting above counts, for each of the
  `webp-threads`. A 4000 × 4000 image, the most that `webp-max-pixels` lets
  through by default, took about 100 MB as JPEG or PNG, and about 500 MB with
  `webp-png-lossless on`. Lower `webp-max-pixels` or the number of threads if that
  is too much.

### CPU

Image conversion is by far the most expensive part. The threads run at a lower
priority than HAProxy's own, but still use the CPU: leave room for them, make the
cache large enough for the images that are asked for often, and put a CDN or cache
that respects `Vary: Accept` in front if you can.

## Limitations

- No AVIF or JPEG XL output, and no resizing.
- SVG is not converted: it scales, and zstd or brotli make it small.
- Requests are not decompressed, and neither are responses from the server.
- zstd's window is limited to 8 MB, the most a browser takes (RFC 9659).
- Changed precompressed files need a reload.
- The image cache is in memory, and starts empty after a restart or reload.

## Development

Needs Docker. Everything is built and tested in a container:

```sh
scripts/build.sh                    # build/plain/haproxy
scripts/test.sh plain tests -n 4

scripts/build.sh asan               # address and undefined behavior sanitizers
scripts/test.sh asan tests -n 4
```

`scripts/build.sh` downloads HAProxy and checks its checksum. The tests start that
HAProxy with a small server behind it, and compare what a client receives byte by
byte or pixel by pixel. Some measure how long a conversion takes: use fewer
workers (`-n 1`) on a slow or busy machine.

| | |
| --- | --- |
| `addon/filter.c` | the filter: which responses, headers, passing the body |
| `addon/encode.c`, `accept.c` | zstd and brotli streams; `Accept` and `Accept-Encoding` |
| `addon/webp.c` | decoding JPEG, PNG and GIF, encoding WebP |
| `addon/pool.c` | the image threads, their queue and the cache |
| `addon/static.c` | precompressed files |
| `addon/config.c` | the `recode-profile` section |
| `tests/` | the tests, with `lab.py` as the harness |

Issues and pull requests are welcome. Please say which HAProxy version you use
(`haproxy -vv`), and include the smallest configuration that shows the problem. A
change in behavior should come with a test.

## License

[GPL version 2](LICENSE) or, at your option, any later version, the same as
HAProxy, which this is compiled into. No code was taken from the nginx modules.

This project is not affiliated with HAProxy Technologies or the HAProxy project.
