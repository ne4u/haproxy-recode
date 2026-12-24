#!/bin/sh
# Builds HAProxy with the addon, inside the dev image.
#   scripts/build.sh          -> build/plain/haproxy
#   scripts/build.sh asan     -> build/asan/haproxy (ASan + UBSan, BUG_ON checks)
set -eu
cd "$(dirname "$0")/.."

VERSION=3.5.2
SHA256=c20a9f99784f39ca0f198df0220db84ce6be2c80bed7d4cd17c5401c8992b9ea
VARIANT=${1:-plain}
IMAGE=haproxy-recode-dev
TARBALL=build/dl/haproxy-$VERSION.tar.gz

case $VARIANT in
plain) FLAGS= ;;
asan)  FLAGS='DEBUG="-DDEBUG_STRICT=2 -DDEBUG_MEMORY_POOLS" ARCH_FLAGS="-g -fsanitize=address,undefined -fno-sanitize=alignment,shift,object-size" OPT_CFLAGS=-O1' ;;
*)     echo "usage: $0 [plain|asan]" >&2; exit 2 ;;
esac

# the image says which Dockerfile it was made from; build it again after a change
MADE_FROM=$(shasum -a 256 Dockerfile | cut -c1-16)
[ "$(docker image inspect -f '{{index .Config.Labels "made-from"}}' $IMAGE 2>/dev/null)" = "$MADE_FROM" ] ||
	docker build -q --label made-from="$MADE_FROM" -t $IMAGE .

OUT=build/$VARIANT
if [ "$(cat "$OUT/.version" 2>/dev/null)" != "$VERSION" ]; then
	mkdir -p build/dl
	[ -f "$TARBALL" ] || curl -fsSL -o "$TARBALL" \
		"https://www.haproxy.org/download/${VERSION%.*}/src/haproxy-$VERSION.tar.gz"
	echo "$SHA256  $TARBALL" | shasum -a 256 -c -
	rm -rf "$OUT" "build/haproxy-$VERSION"
	tar xzf "$TARBALL" -C build
	mv "build/haproxy-$VERSION" "$OUT"
	echo "$VERSION" >"$OUT/.version"
fi
rm -rf "$OUT/recode"
cp -R addon "$OUT/recode"

docker run --rm -v "$PWD:/work" -w "/work/$OUT" $IMAGE sh -c "make haproxy -j${JOBS:-\$(nproc)} \
	TARGET=linux-glibc USE_OPENSSL=1 USE_PCRE2=1 USE_QUIC=1 \
	EXTRA_MAKE=recode $FLAGS"
