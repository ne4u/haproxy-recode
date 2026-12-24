# An image with HAProxy and the addon, to run rather than to develop with:
#
#   docker build -f examples/Dockerfile -t haproxy-recode .
#   docker run --rm -p 8080:8080 -v "$PWD/haproxy.cfg:/etc/haproxy/haproxy.cfg:ro" haproxy-recode
FROM debian:13-slim AS build
ARG HAPROXY_VERSION=3.5.2
ARG HAPROXY_SHA256=c20a9f99784f39ca0f198df0220db84ce6be2c80bed7d4cd17c5401c8992b9ea
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc libc6-dev make curl ca-certificates libssl-dev libpcre2-dev \
        libbrotli-dev libzstd-dev libwebp-dev libjpeg62-turbo-dev libpng-dev libgif-dev
WORKDIR /src
RUN curl -fsSL -o haproxy.tar.gz \
        "https://www.haproxy.org/download/${HAPROXY_VERSION%.*}/src/haproxy-$HAPROXY_VERSION.tar.gz" \
    && echo "$HAPROXY_SHA256  haproxy.tar.gz" | sha256sum -c - \
    && tar xzf haproxy.tar.gz --strip-components 1
COPY addon recode
RUN make -j"$(nproc)" TARGET=linux-glibc USE_OPENSSL=1 USE_PCRE2=1 USE_QUIC=1 EXTRA_MAKE=recode \
    && strip haproxy

FROM debian:13-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates libssl3t64 libpcre2-8-0 libbrotli1 libzstd1 \
        libwebp7 libwebpmux3 libjpeg62-turbo libpng16-16t64 libgif7 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --home-dir /var/lib/haproxy --create-home haproxy
COPY --from=build /src/haproxy /usr/local/sbin/haproxy
USER haproxy
STOPSIGNAL SIGUSR1
ENTRYPOINT ["haproxy"]
CMD ["-W", "-db", "-f", "/etc/haproxy/haproxy.cfg"]
