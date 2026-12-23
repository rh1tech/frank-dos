#!/bin/sh
# The app tests itself: SCRIPT.json has {path, program, args, keys: [[seconds,
# KeyboardEvent code], ...], seconds}. What the window showed is written beside it.
#   app/selftest.sh SCRIPT.json
set -e
cd "$(dirname "$0")/src-tauri"
cargo build --release --features selftest,tauri/custom-protocol
SIDECAR_TEST="$1" ../../target/release/frank-sidecar-app
