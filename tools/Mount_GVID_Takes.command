#!/bin/sh
# SPDX-License-Identifier: Apache-2.0 OR MIT
# Double-click in macOS Finder (or run from Terminal) to mount an entire folder/card
# of .gvid RAW takes as instant zero-copy CinemaDNG folders ready for DaVinci Resolve.
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
GPR_CAM="$SCRIPT_DIR/gpr_cam.py"
if [ ! -f "$GPR_CAM" ] && [ -f "$SCRIPT_DIR/../share/gpr/tools/gpr_cam.py" ]; then
    GPR_CAM="$SCRIPT_DIR/../share/gpr/tools/gpr_cam.py"
fi

TARGET="${1:-}"
if [ -z "$TARGET" ]; then
    # If placed directly inside a camera card / takes folder containing .gvid files, mount it directly!
    if ls "$SCRIPT_DIR"/*.gvid >/dev/null 2>&1; then
        TARGET="$SCRIPT_DIR"
    elif [ -d "$SCRIPT_DIR/takes" ] && ls "$SCRIPT_DIR/takes"/*.gvid >/dev/null 2>&1; then
        TARGET="$SCRIPT_DIR/takes"
    elif command -v osascript >/dev/null 2>&1; then
        TARGET="$(osascript -e 'POSIX path of (choose folder with prompt "Select GVID Takes Folder, SD Card, or SSD to mount for DaVinci Resolve:")' 2>/dev/null || true)"
    fi
fi

if [ -z "$TARGET" ]; then
    echo "No GVID folder or clip selected."
    exit 0
fi

TARGET="${TARGET%/}"
NAME="$(basename "$TARGET" .gvid)"
MNT="${2:-$HOME/Movies/GVID_Virtual_Reel/$NAME}"
mkdir -p "$MNT"
READY_FILE="$(mktemp -t gvid_mount_ready.XXXXXX)"
rm -f "$READY_FILE"

echo "================================================================"
echo " GVID Virtual CinemaDNG Reel Mounter (Zero Disk Extraction)"
echo " Source : $TARGET"
echo " Mount  : $MNT"
echo "================================================================"

(
    i=0
    while [ "$i" -lt 50 ]; do
        if [ -s "$READY_FILE" ]; then
            rm -f "$READY_FILE"
            if command -v open >/dev/null 2>&1; then
                open "$MNT" >/dev/null 2>&1 || true
            fi
            echo ""
            echo "Ready! Drag takes from '$MNT' into DaVinci Resolve Media Pool."
            echo "Press Ctrl+C (or close this window) when finished editing to unmount."
            exit 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    rm -f "$READY_FILE"
) &

exec python3 "$GPR_CAM" mount "$TARGET" "$MNT" --cfr-sync --recover --ready-file "$READY_FILE"
