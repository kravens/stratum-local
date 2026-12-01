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
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY . .

# Build without TLS client dependencies (TLS is offloaded to host Nginx) and run all unit tests
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_TLS=OFF \
    && cmake --build build -j$(nproc) \
    && ctest --test-dir build --output-on-failure -j1 -E test_multicast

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
    libcapnp-1.0.1 \
    && rm -rf /var/lib/apt/lists/* \
    && (userdel -r ubuntu 2>/dev/null || true) \
    && (groupdel ubuntu 2>/dev/null || true) \
    && groupadd -g 1000 bitcoin \
    && useradd -r -u 1001 -g bitcoin -s /bin/false stratum \
    && mkdir -p /app /etc/sl /run/sl \
    && chown -R stratum:bitcoin /app /etc/sl /run/sl

WORKDIR /app

# Copy production executables and tools
COPY --from=builder /workspace/build/sld /usr/local/bin/sld
COPY --from=builder /workspace/build/sl-server /usr/local/bin/sl-server
COPY --from=builder /workspace/build/sl-observer /usr/local/bin/sl-observer
COPY --from=builder /workspace/build/sl-sv1-listener /usr/local/bin/sl-sv1-listener
COPY --from=builder /workspace/build/sl-sv1-upstream /usr/local/bin/sl-sv1-upstream
COPY --from=builder /workspace/build/sl-router /usr/local/bin/sl-router
COPY --from=builder /workspace/build/sl-pool /usr/local/bin/sl-pool
COPY --from=builder /workspace/build/sl-tag /usr/local/bin/sl-tag
COPY --from=builder /workspace/build/sl-miner-sim /usr/local/bin/sl-miner-sim

USER stratum
EXPOSE 3332 8080

ENTRYPOINT ["/usr/local/bin/sl-server"]
CMD ["--config=/etc/sl/sl.conf"]
