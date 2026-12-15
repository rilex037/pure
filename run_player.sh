#!/usr/bin/env bash
set -euo pipefail
ROOT="$(dirname "$0")"
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) exec "$ROOT/bin/windows/PurePlayer.exe" "$@" ;;
    *) exec "$ROOT/bin/linux/PurePlayer" "$@" ;;
esac
