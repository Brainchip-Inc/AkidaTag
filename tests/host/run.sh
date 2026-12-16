#!/bin/sh
# Host tests: plain C modules built with gcc and run on the PC. Run inside the toolchain container.
# ANOMALY_EXPORT_DIR, when set, names an anomaly export directory and adds the golden test. A
# relative path is taken from the directory this script was started from.
set -eu
if [ -n "${ANOMALY_EXPORT_DIR:-}" ]; then
    case "$ANOMALY_EXPORT_DIR" in
        /*) ;;
        *) ANOMALY_EXPORT_DIR="$(pwd)/$ANOMALY_EXPORT_DIR" ;;
    esac
fi
cd "$(dirname "$0")"
# The golden windows hold recorded audio: their converted form goes under the ignored models/.
GOLDEN_HOST_DIRECTORY=../../models/anomaly_golden_host
mkdir -p build

# -ffp-contract=off as in src/CMakeLists.txt: the float arithmetic and its order match the export.
FLAGS="-std=gnu11 -O1 -ffp-contract=off -I../../src/include -I../../src/deps/kissfft"
# shellcheck disable=SC2086
gcc $FLAGS -w -c -o build/kiss_fft.o ../../src/deps/kissfft/kiss_fft.c
# shellcheck disable=SC2086
gcc $FLAGS -w -c -o build/kiss_fftr.o ../../src/deps/kissfft/kiss_fftr.c
# shellcheck disable=SC2086
gcc $FLAGS -Wall -Wextra -Werror -o build/test_anomaly_core test_anomaly_core.c \
    ../../src/core/common/anomaly_core.c build/kiss_fft.o build/kiss_fftr.o -lm

if [ -z "${ANOMALY_EXPORT_DIR:-}" ]; then
    build/test_anomaly_core
    echo "SKIPPED: the golden test needs ANOMALY_EXPORT_DIR"
else
    python3 convert_anomaly_golden.py "$ANOMALY_EXPORT_DIR" "$GOLDEN_HOST_DIRECTORY"
    build/test_anomaly_core "$GOLDEN_HOST_DIRECTORY/golden_windows.bin" \
        "$GOLDEN_HOST_DIRECTORY/anomaly_trailer.bin"
fi
