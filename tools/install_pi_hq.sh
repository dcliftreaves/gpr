#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0 OR MIT
# One-command Raspberry Pi 5 + HQ Camera (IMX477 / CinePi) installer & .deb packager.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

PREFIX="/usr/local"
BUILD_DIR="${REPO_ROOT}/build-pi-cam"
TAKES_DIR="/mnt/ssd/takes"
PORT="8080"
CODEC="an03"
CINEPI_REDIS=""
INSTALL_DEPS=1
ENABLE_SERVICE=1
BUILD_DEB=0
DRY_RUN=0

usage() {
  cat <<EOF
Usage: $(basename "$0") [options]

Builds and installs GPR/GVID single-file RAW camera tools (gpr_libcamera_app,
gpr_capture_app, gpr_render_pipe, stock_video, gpr-cam CLI) on Raspberry Pi OS
(Bookworm aarch64), optionally generates an arm64 .deb package, and enables the
boot-time gpr-cam-live.service Cinema Monitor HUD on port ${PORT}.

Options:
  --prefix DIR          Install prefix (default: ${PREFIX})
  --build-dir DIR       CMake build directory (default: ${BUILD_DIR})
  --takes-dir DIR       Recorded takes directory for live service (default: ${TAKES_DIR})
  --port PORT           HTTP Cinema HUD port (default: ${PORT})
  --codec CODEC         Default live RAW codec: an03|an02|an01|bl01|vc5 (default: ${CODEC})
  --cinepi-redis HOST   Optional CinePi Redis endpoint (e.g. 127.0.0.1:6379)
  --build-deb           Also generate a Debian .deb package via CPack
  --no-deps             Skip apt-get dependency installation
  --no-service          Skip systemd gpr-cam-live.service installation
  --dry-run             Print commands without executing them
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --takes-dir) TAKES_DIR="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --codec) CODEC="$2"; shift 2 ;;
    --cinepi-redis) CINEPI_REDIS="$2"; shift 2 ;;
    --build-deb) BUILD_DEB=1; shift ;;
    --no-deps) INSTALL_DEPS=0; shift ;;
    --no-service) ENABLE_SERVICE=0; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
  esac
done

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "[dry-run] $*"
  else
    "$@"
  fi
}

if [[ "${INSTALL_DEPS}" -eq 1 ]]; then
  run_cmd sudo apt-get update
  run_cmd sudo apt-get install -y \
    libcamera-dev libturbojpeg0-dev avahi-daemon pkg-config cmake g++ zlib1g-dev \
    ffmpeg python3 python3-numpy python3-tifffile alsa-utils
fi

CPACK_ARGS=(-DGPR_BUILD_PACKAGE=OFF -DGPR_CPACK_DEB=OFF)
if [[ "${BUILD_DEB}" -eq 1 ]]; then
  CPACK_ARGS=(-DGPR_BUILD_PACKAGE=ON -DGPR_CPACK_DEB=ON)
fi

run_cmd cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
  -DGPR_BUILD_SDK=OFF \
  -DGPR_BUILD_STILL_APPS=OFF \
  -DGPR_BUILD_LEGACY_CLI=OFF \
  -DGPR_ENABLE_VIDEO=ON \
  -DGPR_BUILD_CAPTURE_APP=ON \
  -DGPR_BUILD_STOCK_VIDEO_EXPERIMENT=ON \
  -DGPR_BUILD_LIBCAMERA_APP=ON \
  "${CPACK_ARGS[@]}"

JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
run_cmd cmake --build "${BUILD_DIR}" -j"${JOBS}"
run_cmd sudo cmake --install "${BUILD_DIR}"

if [[ "${DRY_RUN}" -eq 0 ]]; then
  sudo tee "${PREFIX}/bin/gpr-cam" >/dev/null <<EOF
#!/usr/bin/env bash
exec python3 "${PREFIX}/share/gpr/tools/gpr_cam.py" "\$@"
EOF
  sudo chmod +x "${PREFIX}/bin/gpr-cam"
else
  echo "[dry-run] create ${PREFIX}/bin/gpr-cam wrapper -> ${PREFIX}/share/gpr/tools/gpr_cam.py"
fi

if [[ "${BUILD_DEB}" -eq 1 ]]; then
  run_cmd cpack --config "${BUILD_DIR}/CPackConfig.cmake" -G DEB -B "${BUILD_DIR}/packages"
fi

if [[ "${ENABLE_SERVICE}" -eq 1 ]]; then
  SERVICE_USER="${SUDO_USER:-$(id -un)}"
  REDIS_ARG=""
  if [[ -n "${CINEPI_REDIS}" ]]; then
    REDIS_ARG=" --cinepi-redis ${CINEPI_REDIS}"
  fi
  run_cmd sudo mkdir -p "${TAKES_DIR}"
  run_cmd sudo chown "${SERVICE_USER}:${SERVICE_USER}" "${TAKES_DIR}"
  if [[ "${DRY_RUN}" -eq 0 ]]; then
    sudo tee /etc/systemd/system/gpr-cam-live.service >/dev/null <<EOF
[Unit]
Description=GPR/GVID Pi HQ RAW Cinema Live Monitor (:${PORT})
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=${SERVICE_USER}
Group=video
SupplementaryGroups=audio render plugdev
ExecStart=${PREFIX}/bin/gpr_libcamera_app --live --output-dir ${TAKES_DIR} --http-port ${PORT} --codec ${CODEC} --width 2028 --height 1520 --fps 24 --queue 12 --warmup-frames 10${REDIS_ARG}
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
    sudo systemctl daemon-reload
    sudo systemctl enable --now gpr-cam-live.service
    if [[ -d /etc/avahi/services ]]; then
      sudo tee /etc/avahi/services/gpr-cinema.service >/dev/null <<EOF
<?xml version="1.0" standalone='no'?>
<!DOCTYPE service-group SYSTEM "avahi-service.dtd">
<service-group>
  <name replace-wildcards="yes">GPR Cinema (%h)</name>
  <service>
    <type>_gprcam._tcp</type>
    <port>${PORT}</port>
  </service>
</service-group>
EOF
      sudo systemctl restart avahi-daemon || true
    fi
  else
    echo "[dry-run] write and enable /etc/systemd/system/gpr-cam-live.service and /etc/avahi/services/gpr-cinema.service"
  fi
fi

echo "GPR/GVID Pi HQ Camera installation complete (prefix=${PREFIX}, HUD=http://$(hostname -I 2>/dev/null | awk '{print $1}' || echo '<pi-ip>'):${PORT}/)."
