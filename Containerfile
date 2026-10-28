# syntax=docker/dockerfile:1
# ------------------------------------------------------------------------------
# Stage 1: Build & Test Environment
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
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
    && ctest --test-dir build --output-on-failure

# ------------------------------------------------------------------------------
# Stage 2: Minimal Production Runtime Image
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    libcapnp-1.0.1 \
    && rm -rf /var/lib/apt/lists/* \
    && (userdel -r ubuntu 2>/dev/null || true) \
    && (groupdel ubuntu 2>/dev/null || true) \
    && groupadd -g 1000 bitcoin \
    && useradd -r -u 1001 -g bitcoin -s /bin/false stratum \
    && mkdir -p /app /etc/stratum-local /run/stratum-local \
    && chown -R stratum:bitcoin /app /etc/stratum-local /run/stratum-local

WORKDIR /app

# Copy production executables and tools
COPY --from=builder /workspace/build/stratum-locald /usr/local/bin/stratum-locald
COPY --from=builder /workspace/build/stratum-observer /usr/local/bin/stratum-observer
COPY --from=builder /workspace/build/stratum-sv1-miner-gateway /usr/local/bin/stratum-sv1-miner-gateway
COPY --from=builder /workspace/build/stratum-sv1-pool-proxy /usr/local/bin/stratum-sv1-pool-proxy
COPY --from=builder /workspace/build/stratum-failover /usr/local/bin/stratum-failover
COPY --from=builder /workspace/build/stratum-splitter /usr/local/bin/stratum-splitter
COPY --from=builder /workspace/build/stratum-pool /usr/local/bin/stratum-pool
COPY --from=builder /workspace/build/stratum-miner-sim /usr/local/bin/stratum-miner-sim

USER stratum
EXPOSE 3332 8080

ENTRYPOINT ["/usr/local/bin/stratum-locald"]
CMD ["--config=/etc/stratum-local/stratum-local.conf"]
