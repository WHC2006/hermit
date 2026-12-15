#!/usr/bin/env bash
# Upload release files to the Gitea release vVERSION, creating the release
# (and its tag at HEAD) when missing.
#   GITEA_TOKEN=... scripts/release.sh FILE...
# Each FILE's FILE.sha256 is uploaded too when it exists; assets of the same
# name are replaced. Several CI jobs may call this at once: the first creates
# the release, the others find it. The token is only read from the
# environment and handed to curl on stdin: it never appears in argv, on disk
# or in the output.
#
# CI: set GITEA_TOKEN (or GITHUB_TOKEN), CST_GITEA, CST_REPO. The remote-branch
# check is skipped under GITEA_ACTIONS / GITHUB_ACTIONS / CI.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib_release.sh
. "$ROOT/scripts/lib_release.sh"
SERVER="${CST_GITEA:-${GITHUB_SERVER_URL:-https://git.whcself.xyz}}"
REPO="${CST_REPO:-${GITHUB_REPOSITORY:-WHC/Hermit}}"
API="$SERVER/api/v1/repos/$REPO"

TOKEN="${GITEA_TOKEN:-${GITHUB_TOKEN:-}}"
[[ -n "$TOKEN" ]] || {
  echo "set GITEA_TOKEN (a Gitea token with write:repository)" >&2
  exit 1
}
[[ $# -gt 0 ]] || { echo "usage: $0 FILE..." >&2; exit 1; }
command -v python3 >/dev/null || { echo "missing python3" >&2; exit 1; }

files=()
for f in "$@"; do
  [[ -f "$f" ]] || { echo "missing $f" >&2; exit 1; }
  f="$(cd "$(dirname "$f")" && pwd)/$(basename "$f")"
  files+=("$f")
  [[ "$f" != *.sha256 && -f "$f.sha256" ]] && files+=("$f.sha256")
done
cd "$ROOT"

ver="$(cst_version)"
tag="v$ver"

# If this job was triggered by a version tag, it must match cst_version.h.
if [[ "${GITHUB_REF:-}" == refs/tags/v* ]]; then
  ref_tag="${GITHUB_REF#refs/tags/}"
  if [[ "$ref_tag" != "$tag" ]]; then
    echo "pushed tag $ref_tag != cst_version.h $tag; bump include/cst_version.h" >&2
    exit 1
  fi
fi

api() { # METHOD PATH [curl args...]
  local m="$1" p="$2"
  shift 2
  # --http1.1: some Gitea front ends drop the TLS connection when curl
  # offers HTTP/2 on an asset upload and the upload then dies with
  # "unexpected eof while reading".
  printf 'Authorization: token %s\n' "$TOKEN" |
    curl -fsS --http1.1 -X "$m" -H @- "$API$p" "$@"
}
json() { # CODE [ARGS...]: d = the JSON on stdin, ARGS in sys.argv[1:]
  local code="$1"
  shift
  python3 -c "import json,sys; d=json.load(sys.stdin); $code" "$@"
}

BODY="Hermit $ver

Every platform has an app, not just a CLI: double-click and a Hermit window opens
(Linux: the AppImage's desktop entry; Windows: the Hermit start-menu shortcut;
Android: the launcher icon). The TUI is still there — run hermit in a terminal.

Linux (static, musl): hermit-$ver-linux-{x86_64,x86,aarch64}.tar.gz — extract and run ./hermit. No GUI toolkit is linked, so --app prints a hint; use --web there.

Linux desktop: Hermit-$ver-x86_64.AppImage — chmod +x and double-click, or run with --app. The window is a real GTK/WebKitGTK window; without WebKitGTK on the machine the same file falls back to the browser front end.

Windows x86_64: hermit-$ver-windows-x86_64.zip — extract, run hermit.exe, or use install_windows.ps1. The start-menu entry opens the WebView2 window (--app). hermit-$ver-windows-x86_64-setup.exe is the same tree as a per-user NSIS installer. The bundled shell is lazybox's full profile (446 applets), so run_shell finds the same tools on Windows as on Linux.

Android (arm64-v8a, API 24+): hermit-$ver-arm64-v8a.apk.

Env: HERMIT_* preferred; CST_* still accepted. Config: ~/.config/hermit (falls back to ~/.config/cst-agent).

Every file has a .sha256 next to it."

# The published assets' checksums go in the body itself, so they can be read
# (and pasted into a verification command) without downloading the .sha256
# files. Only the files this run uploads are listed, and only when they have
# one, so a partial repack never advertises a stale hash.
sha_block=""
for f in "${files[@]}"; do
  [[ "$f" == *.sha256 ]] && continue
  [[ -f "$f.sha256" ]] || continue
  sha_block+="$(awk '{print $1}' "$f.sha256")  $(basename "$f")"$'\n'
done
if [[ -n "$sha_block" ]]; then
  BODY+=$'\n\n'"## SHA-256"$'\n\n```\n'"$sha_block"'```'
fi

if rel="$(api GET "/releases/tags/$tag" 2>/dev/null)"; then
  echo "==> release $tag exists"
else
  head="$(git rev-parse HEAD)"
  if [[ -z "${CI:-}${GITEA_ACTIONS:-}${GITHUB_ACTIONS:-}" ]]; then
    if ! git branch -r --contains "$head" 2>/dev/null | grep -q .; then
      echo "HEAD $head is not on any remote branch; push it first" >&2
      exit 1
    fi
  fi
  echo "==> creating release $tag at $head"
  body="$(python3 -c 'import json,sys; print(json.dumps({"tag_name": sys.argv[1], "target_commitish": sys.argv[2], "name": "Hermit " + sys.argv[1], "body": sys.argv[3]}))' "$tag" "$head" "$BODY")"
  create_err="$(mktemp)"
  if ! rel="$(api POST /releases -H 'Content-Type: application/json' -d "$body" 2>"$create_err")"; then
    # Another job created it first (409), or the tag/commit is missing on the
    # mirror (common when Gitea lags GitHub). Surface the API body either way.
    echo "create release $tag failed:" >&2
    head -c 800 "$create_err" >&2 || true
    echo >&2
    # Another job created it first (409).
    rel=""
    for _ in 1 2 3 4 5 6; do
      sleep 5
      rel="$(api GET "/releases/tags/$tag" 2>/dev/null)" && break
      rel=""
    done
    rm -f "$create_err"
    [[ -n "$rel" ]] || {
      echo "could not create or find release $tag" >&2
      echo "hint: ensure $tag (commit $head) exists on $SERVER/$REPO before mirroring" >&2
      exit 1
    }
    echo "==> release $tag created by another job"
  else
    rm -f "$create_err"
  fi
fi
id="$(json 'print(d["id"])' <<<"$rel")"

for f in "${files[@]}"; do
  name="$(basename "$f")"
  old="$(json "print(' '.join(str(a['id']) for a in d.get('assets') or [] if a['name'] == sys.argv[1]))" "$name" <<<"$rel")"
  for aid in $old; do
    echo "==> replacing $name"
    api DELETE "/releases/$id/assets/$aid" >/dev/null
  done
  echo "==> upload $name"
  # A runner uploading to a distant mirror spends most of its time waiting
  # (~90 s per file, the 100-byte .sha256 included), so a single stuck request
  # must fail and be retried rather than sit until the job timeout. The
  # elapsed time is printed because "upload x" with no follow-up line is how
  # this looked when the job was cancelled mid-way.
  t0=$(date +%s)
  api POST "/releases/$id/assets?name=$name" -F "attachment=@$f" \
    --max-time 300 --retry 2 --retry-delay 5 >/dev/null
  echo "    $name: $(( $(date +%s) - t0 ))s"
done
echo "$SERVER/$REPO/releases/tag/$tag"
