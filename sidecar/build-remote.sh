#!/bin/sh
# Builds the sidecar tool on a Linux host with Docker, over ssh, from the
# working tree, and brings the result to sidecar/out/.
#   sidecar/build-remote.sh HOST [linux-x86_64|linux-aarch64|windows ...]
set -e
HOST=${1:?which host}; shift
[ $# -gt 0 ] || set -- linux-x86_64
TOP=$(cd "$(dirname "$0")/.." && pwd)
DIR=frank-sidecar-build
ssh "$HOST" "mkdir -p $DIR/src $DIR/cache"
rsync -a --delete --include=/host/*** --include=/src/*** --include=/floppy/*** --include=/tools/ \
    --include=/tools/mkrom.py --include=/tools/mkfloppy.py --include=/apps/ --include=/apps/api/*** --include=/boards/*** \
    --include=/frank-sdk/ --include=/frank-sdk/drivers/ --include=/frank-sdk/drivers/storage/ \
    --include=/frank-sdk/drivers/storage/fatfs/*** \
    --exclude=/sidecar/target --exclude=/sidecar/out --exclude=node_modules --include=/sidecar/*** \
    --exclude=* "$TOP/" "$HOST:$DIR/src/"
ssh "$HOST" "docker build -q -t frank-sidecar-build $DIR/src/sidecar/docker"
mkdir -p "$TOP/sidecar/out"
for t in "$@"; do
    case $t in
    linux-x86_64)  triple=x86_64-unknown-linux-gnu;  pkg=frank-sidecar; bin=frank-sidecar ;;
    linux-aarch64) triple=aarch64-unknown-linux-gnu; pkg=frank-sidecar; bin=frank-sidecar ;;
    windows)       triple=x86_64-pc-windows-gnu;     pkg="frank-sidecar -p frank-sidecar-app --features tauri/custom-protocol"
                   bin="frank-sidecar.exe frank-sidecar-app.exe WebView2Loader.dll" ;;
    *) echo "$t?" >&2; exit 2 ;;
    esac
    ssh "$HOST" "docker run --rm -u \$(id -u):\$(id -g) -e HOME=/tmp -e CARGO_HOME=/cache/cargo -e CARGO_TARGET_DIR=/cache/target \
        -v \$PWD/$DIR/src:/src -v \$PWD/$DIR/cache:/cache -w /src/sidecar frank-sidecar-build \
        cargo build --release --target $triple -p $pkg"
    mkdir -p "$TOP/sidecar/out/$t"
    for b in $bin; do
        scp -q "$HOST:$DIR/cache/target/$triple/release/$b" "$TOP/sidecar/out/$t/" || echo "$t: no $b" >&2
    done
    ls -l "$TOP/sidecar/out/$t"
done
