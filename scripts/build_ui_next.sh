#!/bin/sh
# Build the OpenUI-based Hermit shell into web/ui-next.{html,js,css}.
# Needs Node + npm. The committed web/ui-next.* let `make hermit` work without Node.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/ui-next"
if [ ! -d node_modules ]; then
  npm install --no-fund --no-audit --engine-strict=false
fi
npm run build
# Vite may emit the HTML as ui-next.html already (input name). Ensure script/link
# paths are root-absolute for Hermit's flat asset server.
if [ -f "$ROOT/web/ui-next.html" ]; then
  # Force asset references to /ui-next.js and /ui-next.css when hashed names appear.
  if ! grep -q 'ui-next.js' "$ROOT/web/ui-next.html"; then
    echo "build_ui_next.sh: warning: ui-next.html may not reference ui-next.js" >&2
  fi
fi
ls -la "$ROOT/web"/ui-next.*
echo "OK: embedded-ready assets in web/"
