#!/bin/sh
# Clone (or refresh) thesysdev/open-intelligent-ui and run its Next.js demo
# as a local sidecar. Hermit's /oui page can iframe it with ?src=local.
#
#   sh scripts/run_oui_demo.sh           # npm run dev on :3000
#   sh scripts/run_oui_demo.sh gallery   # print the no-key gallery URL
#   sh scripts/run_oui_demo.sh --dir DIR # use an existing checkout
#
# Needs: git, Node (>=22; upstream asks for 24 — we pass --engine-strict=false),
# npm. Does not touch Hermit's C build or the default chat shell.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REPO_URL="${OUI_REPO_URL:-https://github.com/thesysdev/open-intelligent-ui.git}"
# Pin when set; otherwise track upstream main HEAD at clone/fetch time.
PIN="${OUI_REF:-}"
DIR="${OUI_DIR:-$ROOT/.cache/open-intelligent-ui}"
PORT="${OUI_PORT:-3000}"
CMD="dev"

while [ $# -gt 0 ]; do
  case "$1" in
    --dir) DIR="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --ref) PIN="$2"; shift 2 ;;
    gallery|--gallery)
      echo "http://127.0.0.1:${PORT}/gallery"
      echo "(start the sidecar first: sh scripts/run_oui_demo.sh)"
      exit 0
      ;;
    -h|--help)
      sed -n '2,12p' "$0"
      exit 0
      ;;
    *) CMD="$1"; shift ;;
  esac
done

if ! command -v git >/dev/null 2>&1; then
  echo "run_oui_demo.sh: git is required" >&2
  exit 1
fi
if ! command -v npm >/dev/null 2>&1; then
  echo "run_oui_demo.sh: npm is required" >&2
  exit 1
fi

mkdir -p "$(dirname "$DIR")"
if [ ! -d "$DIR/.git" ]; then
  echo "== clone $REPO_URL -> $DIR"
  git clone --depth 1 "$REPO_URL" "$DIR"
fi

echo "== refresh $DIR"
git -C "$DIR" fetch --depth 1 origin "${PIN:-HEAD}"
if [ -n "$PIN" ]; then
  git -C "$DIR" checkout --detach "$PIN"
else
  git -C "$DIR" checkout --detach FETCH_HEAD
fi
echo "   at $(git -C "$DIR" rev-parse --short HEAD)"

cd "$DIR"
if [ ! -f .env ] && [ -f .env.example ]; then
  cp .env.example .env
  echo "== wrote .env from .env.example (add THESYS_API_KEY or LLM_* for live chat)"
fi

echo "== npm install"
npm install --no-fund --no-audit --engine-strict=false

echo "== Open Intelligent UI on http://127.0.0.1:${PORT}/"
echo "   no-key gallery: http://127.0.0.1:${PORT}/gallery"
echo "   Hermit mount:   hermit --web  →  http://127.0.0.1:8787/oui?src=local"
echo "   Hermit gallery: http://127.0.0.1:8787/oui?src=gallery"
export PORT
exec npm run "$CMD" -- --port "$PORT" --hostname 127.0.0.1
