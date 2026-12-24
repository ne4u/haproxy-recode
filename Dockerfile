# Build and test environment. The HAProxy source and the build trees live
# under build/ in the bind-mounted checkout, not in the image.
FROM debian:13-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc libc6-dev make libssl-dev libpcre2-dev \
        libbrotli-dev libzstd-dev libwebp-dev libjpeg62-turbo-dev libpng-dev libgif-dev \
        python3 python3-pytest python3-pytest-xdist python3-pil python3-brotli \
        python3-zstandard nghttp2-client curl ca-certificates \
        procps binutils gdb libasan8 libubsan1 \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
