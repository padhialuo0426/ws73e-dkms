#!/usr/bin/env bash
set -euo pipefail
exec make -C "$1" M="$PWD" -j "$2" modules
