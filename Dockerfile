# syntax=docker/dockerfile:1
# ------------------------------------------------------------------------------
# Stage 1: Build & Test Environment
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

ARG APT_MIRROR=archive.ubuntu.com
ENV DEBIAN_FRONTEND=noninteractive

RUN if [ "${APT_MIRROR}" != "archive.ubuntu.com" ]; then \
        sed -i "s|archive.ubuntu.com|${APT_MIRROR}|g; s|security.ubuntu.com|${APT_MIRROR}|g" /etc/apt/sources.list.d/ubuntu.sources; \
    fi \
    && apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    pkg-config \
    capnproto \
    libcapnp-dev \
    libssl-dev \
    zlib1g-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY . .

# Build (with native outbound TLS and static Cap'n Proto / OpenSSL / libstdc++) and run tests, then install stripped binaries
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_TLS=ON -DSTATIC_LINK=ON \
    && cmake --build build -j$(nproc) \
    && ctest --test-dir build --output-on-failure -j1 -E test_multicast \
    && cmake --install build --prefix /install --strip

# ------------------------------------------------------------------------------
# Stage 2: Minimal Production Runtime Image
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ARG APT_MIRROR=archive.ubuntu.com
ENV DEBIAN_FRONTEND=noninteractive

RUN if [ "${APT_MIRROR}" != "archive.ubuntu.com" ]; then \
        sed -i "s|archive.ubuntu.com|${APT_MIRROR}|g; s|security.ubuntu.com|${APT_MIRROR}|g" /etc/apt/sources.list.d/ubuntu.sources; \
    fi \
    && apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && (userdel -r ubuntu 2>/dev/null || true) \
    && (groupdel ubuntu 2>/dev/null || true) \
    && useradd -r -u 1000 -s /bin/false -d /app stratum \
    && mkdir -p /app /etc/sl \
    && chown -R stratum:stratum /app /etc/sl

WORKDIR /app

# Copy installed binaries and configuration templates
COPY --from=builder /install/bin/ /usr/local/bin/
COPY --from=builder /install/etc/sl/ /etc/sl/

USER stratum

# 3332: Direct Framed TCP (sl-server)
# 4332: Native Framed TLS
# 8080: Web/REST/WS/Prometheus (sl-observer)
# 3333: SV1 Listener (sl-sv1-listener)
EXPOSE 3332 4332 8080 3333

ENTRYPOINT ["/usr/local/bin/sl-server"]
CMD ["--help"]

# ------------------------------------------------------------------------------
# Stage 3: Clean Artifact Export Stage (used with --output type=local)
# ------------------------------------------------------------------------------
FROM scratch AS artifacts
COPY --from=builder /install /


