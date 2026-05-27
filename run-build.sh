#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOCKER_IMAGE="${SMP_DOCKER_IMAGE:-ubuntu:24.04}"
OUT_DIR="${SMP_OUT_DIR:-$ROOT_DIR/dist}"

APT_PACKAGES=(
  autoconf
  automake
  build-essential
  clang-18
  curl
  git
  libarchive-tools
  libtool
  lld-18
  makepkg
  meson
  pacman-package-manager
  pkg-config
  tcl
  xxd
  zip
)

usage() {
  cat <<'EOF'
Build `shadowmountplus.elf` and `micromount.elf` in Docker.

Usage:
  ./run-build.sh

Optional env vars:
  SMP_DOCKER_IMAGE            Ubuntu-like build image (default: ubuntu:24.04).
  SMP_LOCAL_BUILD_IMAGE       Local cached image tag (default: generated from SMP_DOCKER_IMAGE).
  SMP_FORCE_REBUILD_IMAGE=1   Rebuild cached local image (re-runs apt install in image layer).
  SMP_DISABLE_IMAGE_CACHE=1   Disable cached image and run apt install inside container every run.
  SMP_OUT_DIR                 Output directory for copied ELFs (default: ./dist).
  SMP_SKIP_APT=1              Skip apt install entirely (useful for pre-provisioned image).
  SMP_FORCE_REBUILD_PKGS=1    Rebuild sdk/sqlite pacman packages even if cached archives exist.

Examples:
  ./run-build.sh
  SMP_DOCKER_IMAGE=ubuntu:24.04 ./run-build.sh
  SMP_FORCE_REBUILD_IMAGE=1 ./run-build.sh
  SMP_DISABLE_IMAGE_CACHE=1 ./run-build.sh
  SMP_SKIP_APT=1 SMP_DOCKER_IMAGE=your-prebuilt-image ./run-build.sh

Notes:
  - This follows `.github/workflows/ps5.yml` setup:
    apt deps -> build/install ps5-payload-sdk -> build/install sqlite -> make clean all.
  - By default apt deps are baked into a local cached image and reused between runs.
  - ELFs are left in repo root and copied to ./dist.
EOF
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  usage
  exit 0
fi

if ! command -v docker >/dev/null 2>&1; then
  echo "[run-build.sh] Docker is not installed or not in PATH." >&2
  exit 1
fi

mkdir -p "$OUT_DIR"

echo "[run-build.sh] Using image: $DOCKER_IMAGE"
if ! docker image inspect "$DOCKER_IMAGE" >/dev/null 2>&1; then
  echo "[run-build.sh] Image not found locally; pulling..."
  docker pull "$DOCKER_IMAGE"
fi

sanitize_image_key() {
  printf '%s' "$1" |
    tr '[:upper:]' '[:lower:]' |
    tr '/:@' '---' |
    tr -cd '[:alnum:]._-'
}

DEFAULT_LOCAL_BUILD_IMAGE="smp-build-cache:$(sanitize_image_key "$DOCKER_IMAGE")"
LOCAL_BUILD_IMAGE="${SMP_LOCAL_BUILD_IMAGE:-$DEFAULT_LOCAL_BUILD_IMAGE}"
FORCE_REBUILD_IMAGE="${SMP_FORCE_REBUILD_IMAGE:-0}"
DISABLE_IMAGE_CACHE="${SMP_DISABLE_IMAGE_CACHE:-0}"
CONTAINER_SKIP_APT="${SMP_SKIP_APT:-0}"
RUNTIME_IMAGE="$DOCKER_IMAGE"
APT_PACKAGES_INLINE="$(printf '%s ' "${APT_PACKAGES[@]}")"

if [[ "$CONTAINER_SKIP_APT" != "1" ]]; then
  if [[ "$DISABLE_IMAGE_CACHE" == "1" ]]; then
    echo "[run-build.sh] SMP_DISABLE_IMAGE_CACHE=1, apt packages will be installed during this run."
    CONTAINER_SKIP_APT="0"
  else
    if [[ "$FORCE_REBUILD_IMAGE" == "1" ]] || ! docker image inspect "$LOCAL_BUILD_IMAGE" >/dev/null 2>&1; then
      echo "[run-build.sh] Preparing local cached build image: $LOCAL_BUILD_IMAGE"
      docker build -t "$LOCAL_BUILD_IMAGE" -f - "$ROOT_DIR" <<EOF
FROM $DOCKER_IMAGE
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y $APT_PACKAGES_INLINE && rm -rf /var/lib/apt/lists/*
EOF
    else
      echo "[run-build.sh] Reusing cached build image: $LOCAL_BUILD_IMAGE"
    fi
    RUNTIME_IMAGE="$LOCAL_BUILD_IMAGE"
    CONTAINER_SKIP_APT="1"
  fi
fi

BUILD_CMD=$(cat <<'EOF'
set -euo pipefail
cd /workspace

HOST_UID="${HOST_UID:-1000}"
HOST_GID="${HOST_GID:-1000}"
BUILDER_USER="smpbuilder"

if [ "${SMP_SKIP_APT:-0}" != "1" ]; then
  apt-get update
  DEBIAN_FRONTEND=noninteractive apt-get install -y \
    autoconf \
    automake \
    build-essential \
    clang-18 \
    curl \
    git \
    libarchive-tools \
    libtool \
    lld-18 \
    makepkg \
    meson \
    pacman-package-manager \
    pkg-config \
    tcl \
    xxd \
    zip
fi

if [ ! -d /workspace/pacbrew-repo/.git ]; then
  rm -rf /workspace/pacbrew-repo
  git clone --depth 1 https://github.com/ps5-payload-dev/pacbrew-repo /workspace/pacbrew-repo
fi

if [ ! -d /workspace/ps5-sdk/.git ]; then
  rm -rf /workspace/ps5-sdk
  git clone --depth 1 https://github.com/ps5-payload-dev/sdk /workspace/ps5-sdk
fi

if ! getent group "$BUILDER_USER" >/dev/null 2>&1; then
  groupadd -g "$HOST_GID" "$BUILDER_USER" 2>/dev/null || groupadd "$BUILDER_USER"
fi
if ! id -u "$BUILDER_USER" >/dev/null 2>&1; then
  useradd -m -s /bin/bash -u "$HOST_UID" -g "$BUILDER_USER" "$BUILDER_USER" || \
    useradd -m -s /bin/bash -g "$BUILDER_USER" "$BUILDER_USER"
fi

if [ "${SMP_FORCE_REBUILD_PKGS:-0}" != "1" ] && ls /workspace/pacbrew-repo/sdk/ps5-payload-*.pkg.tar.gz >/dev/null 2>&1; then
  echo "[run-build.sh] Reusing cached sdk package"
else
  su - "$BUILDER_USER" -c 'cd /workspace/pacbrew-repo/sdk && makepkg -c -f'
fi
cd /workspace/pacbrew-repo/sdk
pacman --noconfirm -U ./ps5-payload-*.pkg.tar.gz

if [ "${SMP_FORCE_REBUILD_PKGS:-0}" != "1" ] && ls /workspace/pacbrew-repo/sqlite/ps5-payload-*.pkg.tar.gz >/dev/null 2>&1; then
  echo "[run-build.sh] Reusing cached sqlite package"
else
  su - "$BUILDER_USER" -c 'cd /workspace/pacbrew-repo/sqlite && makepkg -c -f'
fi
cd /workspace/pacbrew-repo/sqlite
pacman --noconfirm -U ./ps5-payload-*.pkg.tar.gz

cd /workspace
make clean all PS5_SCE_STUBS_DIR="/workspace/ps5-sdk/sce_stubs"
chown "$HOST_UID":"$HOST_GID" /workspace/shadowmountplus.elf /workspace/micromount.elf || true
EOF
)

echo "[run-build.sh] Building in container..."
docker run --rm \
  -e SMP_SKIP_APT="$CONTAINER_SKIP_APT" \
  -e SMP_FORCE_REBUILD_PKGS="${SMP_FORCE_REBUILD_PKGS:-0}" \
  -e HOST_UID="$(id -u)" \
  -e HOST_GID="$(id -g)" \
  -v "$ROOT_DIR:/workspace" \
  -w /workspace \
  "$RUNTIME_IMAGE" \
  /bin/bash -lc "$BUILD_CMD"

if [[ ! -f "$ROOT_DIR/shadowmountplus.elf" ]]; then
  echo "[run-build.sh] Build did not produce shadowmountplus.elf" >&2
  exit 1
fi
if [[ ! -f "$ROOT_DIR/micromount.elf" ]]; then
  echo "[run-build.sh] Build did not produce micromount.elf" >&2
  exit 1
fi

mv -f "$ROOT_DIR/shadowmountplus.elf" "$OUT_DIR/shadowmountplus.elf"
mv -f "$ROOT_DIR/micromount.elf" "$OUT_DIR/micromount.elf"

echo "[run-build.sh] Done. Artifacts:"
echo "  - $OUT_DIR/shadowmountplus.elf"
echo "  - $OUT_DIR/micromount.elf"

