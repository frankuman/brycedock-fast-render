#!/usr/bin/env bash
set -euo pipefail
source_dir=$(cd -- "$(dirname -- "$0")/native" && pwd)
docker build -t brycedock-fast-render-build "$source_dir"
docker run --rm --user "$(id -u):$(id -g)" -v "$source_dir:/src" brycedock-fast-render-build
