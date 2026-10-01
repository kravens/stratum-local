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

# Build and run all unit tests
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j$(nproc) \
    && ctest --test-dir build --output-on-failure

# ------------------------------------------------------------------------------
# Stage 2: Minimal Runtime Image
# ------------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    libcapnp-1.0.1 \
    libssl3 \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && useradd -r -s /bin/false stratum

WORKDIR /app

# Copy compiled binaries and test runners
COPY --from=builder /workspace/build/tests/test_varint /usr/local/bin/
COPY --from=builder /workspace/build/tests/test_capnp_wire /usr/local/bin/
COPY --from=builder /workspace/build/tests/test_ws_server /usr/local/bin/

USER stratum
EXPOSE 8336 8337

CMD ["/usr/local/bin/test_ws_server"]
