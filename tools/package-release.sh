#!/usr/bin/env bash
# ==============================================================================
# package-release.sh
# Builds portable release tarballs for stratum-local using Podman or Docker Buildx.
# ==============================================================================
set -euo pipefail

VERSION="${1:-}"
TARGET_ARCH="${2:-x86_64}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DIST_DIR="${REPO_ROOT}/dist"

if [ -z "${VERSION}" ]; then
    echo "Usage: $0 <version> [x86_64|aarch64|all]"
    echo "Example: $0 v0.1.0 x86_64"
    exit 1
fi

build_tarball() {
    local ARCH="$1"
    local PLATFORM=""

    case "${ARCH}" in
        x86_64|amd64)
            ARCH="x86_64"
            PLATFORM="linux/amd64"
            ;;
        aarch64|arm64)
            ARCH="aarch64"
            PLATFORM="linux/arm64"
            ;;
        *)
            echo "Error: Unsupported architecture '${ARCH}'"
            exit 1
            ;;
    esac

    local PACKAGE_NAME="stratum-local-${VERSION}-${ARCH}-linux-gnu"
    local STAGE_DIR="${DIST_DIR}/.stage-${ARCH}"

    echo "============================================================"
    echo "Building ${PACKAGE_NAME} for ${PLATFORM}..."
    echo "============================================================"

    rm -rf "${STAGE_DIR}"
    mkdir -p "${STAGE_DIR}"

    local HOST_ARCH
    HOST_ARCH="$(uname -m)"
    local DOCKERFILE="${REPO_ROOT}/Dockerfile"
    local PLATFORM_ARGS=("--platform" "${PLATFORM}")

    if [ "${ARCH}" = "aarch64" ] && [ "${HOST_ARCH}" = "x86_64" ] && [ -f "${REPO_ROOT}/Dockerfile.cross-arm64" ]; then
        DOCKERFILE="${REPO_ROOT}/Dockerfile.cross-arm64"
        PLATFORM_ARGS=("--platform" "linux/amd64")
        echo "Using native x86_64 -> aarch64 cross-compilation (${DOCKERFILE})"
    fi

    local BUILD_ARGS=()
    if [ -n "${APT_MIRROR:-}" ] && [ "${DOCKERFILE}" = "${REPO_ROOT}/Dockerfile" ]; then
        BUILD_ARGS+=("--build-arg" "APT_MIRROR=${APT_MIRROR}")
    fi

    if command -v docker >/dev/null 2>&1; then
        # Build and extract only the installed artifacts via Docker Buildx
        docker buildx build \
            -f "${DOCKERFILE}" \
            "${PLATFORM_ARGS[@]}" \
            "${BUILD_ARGS[@]}" \
            --target artifacts \
            --output type=local,dest="${STAGE_DIR}" \
            "${REPO_ROOT}"
    else
        # Rootless Podman extraction workflow
        local TEMP_IMAGE="localhost/stratum-local-builder:${VERSION}-${ARCH}"
        local TEMP_CONTAINER="stratum-local-extract-${ARCH}-$$"
        podman build \
            -f "${DOCKERFILE}" \
            "${PLATFORM_ARGS[@]}" \
            "${BUILD_ARGS[@]}" \
            --target builder \
            -t "${TEMP_IMAGE}" \
            "${REPO_ROOT}"
        podman create --name "${TEMP_CONTAINER}" "${TEMP_IMAGE}"
        podman cp "${TEMP_CONTAINER}:/install/." "${STAGE_DIR}/"
        podman rm "${TEMP_CONTAINER}"
    fi

    local ARCHIVE_DIR="${STAGE_DIR}/${PACKAGE_NAME}"
    mkdir -p "${ARCHIVE_DIR}/bin" "${ARCHIVE_DIR}/etc/sl"

    # Move extracted components into the package root
    cp -a "${STAGE_DIR}/bin/." "${ARCHIVE_DIR}/bin/"
    cp -a "${STAGE_DIR}/etc/sl/." "${ARCHIVE_DIR}/etc/sl/"
    [ -f "${REPO_ROOT}/README.md" ] && cp "${REPO_ROOT}/README.md" "${ARCHIVE_DIR}/"

    mkdir -p "${DIST_DIR}"
    local TARBALL_PATH="${DIST_DIR}/${PACKAGE_NAME}.tar.gz"

    echo "==> Packaging archive: ${TARBALL_PATH}"
    tar -czf "${TARBALL_PATH}" -C "${STAGE_DIR}" "${PACKAGE_NAME}"

    rm -rf "${STAGE_DIR}"
    echo "==> Finished ${PACKAGE_NAME}.tar.gz"
}

mkdir -p "${DIST_DIR}"

if [ "${TARGET_ARCH}" = "all" ]; then
    build_tarball "x86_64"
    build_tarball "aarch64"
else
    build_tarball "${TARGET_ARCH}"
fi

echo "============================================================"
echo "Generating SHA256SUMS..."
echo "============================================================"
(cd "${DIST_DIR}" && sha256sum stratum-local-*.tar.gz > SHA256SUMS)
cat "${DIST_DIR}/SHA256SUMS"

echo "============================================================"
echo "Artifacts successfully created in ${DIST_DIR}/"
echo "============================================================"
