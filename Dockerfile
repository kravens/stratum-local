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
    libssl-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY . .

# Build and run all tests, then install to /install prefix
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j$(nproc) \
    && ctest --test-dir build --output-on-failure \
    && cmake --install build --prefix /install

# ------------------------------------------------------------------------------
# Stage 2: Minimal Production Runtime Image
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    libcapnp-1.0.1 \
    libssl3 \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && useradd -r -u 1000 -s /bin/false -d /app stratum \
    && mkdir -p /app /etc/stratum-local \
    && chown -R stratum:stratum /app /etc/stratum-local

WORKDIR /app

# Copy installed binaries and configuration templates
COPY --from=builder /install/bin/ /usr/local/bin/
COPY --from=builder /install/etc/stratum-local/ /etc/stratum-local/

USER stratum

# 3332: Direct Framed TCP (stratum-locald)
# 4332: Native Framed TLS
# 8080: Web/REST/WS/Prometheus (stratum-observer)
# 3333: Stratum V1 Gateway (stratum-sv1-miner-gateway)
EXPOSE 3332 4332 8080 3333

ENTRYPOINT ["/usr/local/bin/stratum-locald"]
CMD ["--help"]

# ------------------------------------------------------------------------------
# Stage 3: Clean Artifact Export Stage (used with --output type=local)
# ------------------------------------------------------------------------------
FROM scratch AS artifacts
COPY --from=builder /install /


