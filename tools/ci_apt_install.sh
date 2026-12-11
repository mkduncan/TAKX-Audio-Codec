#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
set -euo pipefail

ADD_I386=0
if [ "${1:-}" = "--i386" ]; then
  ADD_I386=1
  shift
fi

if [ "$#" -eq 0 ]; then
  echo "[ci_apt_install] No packages requested (0s)"
  exit 0
fi

is_pkg_available() {
  local pkg="$1"
  case "$pkg" in
    cmake)       command -v cmake >/dev/null 2>&1 ;;
    ninja-build) command -v ninja >/dev/null 2>&1 ;;
    g++)         command -v g++ >/dev/null 2>&1 ;;
    python3)     command -v python3 >/dev/null 2>&1 ;;
    curl)        command -v curl >/dev/null 2>&1 ;;
    unzip)       command -v unzip >/dev/null 2>&1 ;;
    xz-utils)    command -v xz >/dev/null 2>&1 ;;
    ffmpeg)      command -v ffmpeg >/dev/null 2>&1 ;;
    *)
      dpkg-query -W -f='${Status}\n' "$pkg" 2>/dev/null | grep -qx "install ok installed"
      ;;
  esac
}

MISSING=()
for pkg in "$@"; do
  [ -z "$pkg" ] && continue
  if ! is_pkg_available "$pkg"; then
    MISSING+=("$pkg")
  fi
done

if [ "${#MISSING[@]}" -eq 0 ]; then
  echo "[ci_apt_install] All requested packages already available ($*) (0s)"
  exit 0
fi

SECONDS=0
echo "[ci_apt_install] Installing missing packages: ${MISSING[*]}"

sudo rm -f /etc/apt/sources.list.d/microsoft*.list /etc/apt/sources.list.d/microsoft*.sources
if [ "$ADD_I386" -eq 1 ]; then
  sudo dpkg --add-architecture i386
fi

APT_OPTS=(
  -o Acquire::Retries=5
  -o Acquire::http::Timeout=30
  -o Acquire::https::Timeout=30
  -o Acquire::http::Pipeline-Depth=0
  -o Acquire::ForceIPv4=true
  -o Dpkg::Use-Pty=0
)

BACKOFF=(0 10 20)
for attempt in 1 2 3; do
  if [ "$attempt" -gt 1 ]; then
    sleep "${BACKOFF[$((attempt - 1))]}"
    sudo dpkg --configure -a || true
  fi
  EXTRA_INSTALL_FLAGS=(--no-install-recommends)
  if [ "$attempt" -gt 1 ]; then
    EXTRA_INSTALL_FLAGS+=(--fix-missing)
  fi
  echo "[ci_apt_install] Attempt ${attempt}/3 (elapsed ${SECONDS}s)"
  if timeout 120 sudo DEBIAN_FRONTEND=noninteractive apt-get "${APT_OPTS[@]}" update \
     && timeout 300 sudo DEBIAN_FRONTEND=noninteractive apt-get "${APT_OPTS[@]}" install -y "${EXTRA_INSTALL_FLAGS[@]}" "${MISSING[@]}"; then
    echo "[ci_apt_install] Installed (${MISSING[*]}) in ${SECONDS}s"
    exit 0
  fi
  echo "[ci_apt_install] Attempt ${attempt}/3 failed after ${SECONDS}s" >&2
done

echo "[ci_apt_install] ERROR: failed to install (${MISSING[*]}) after 3 attempts (${SECONDS}s)" >&2
exit 1
