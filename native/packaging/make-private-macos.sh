#!/usr/bin/env bash
# The macOS PRIVATE edition of exFAT Image Builder, from a built and signed app
# (never a public download, never in the repository).
#
#   packaging/make-private-macos.sh --app-zip <exFAT-Image-Builder-macos-<arch>.app.zip>
#                                   --private-tools <dir> [--out-dir <dir>] [--with-wine]
#
# <app zip>: what make-release-unix.sh writes on a Mac next to the .dmg (the
#   CI artefact native-macos-<arch>-packages has it). <dir>: fpkg-toolkit/,
#   fpkg-cli/ (the macOS build for that processor), optionally youtube/ and
#   wine/ (bin/wine).
# Wine is left out by default (from 5.3.0): the app downloads it once, on
#   first need, from the release "wine-macos-11.17" of this project and checks
#   it against the SHA-256 pinned in engines/fpkg/WineDownload.cpp (about
#   64 MB once instead of 400 MB in every edition). --with-wine still copies
#   <dir>/wine/, for an edition that must work offline.
# Runs on macOS or Linux (WSL): the app is not changed, so its signature stays
# valid. The private files go into a "tools" folder next to it, where the app
# looks for them (Paths::bundledToolsDir) and clears their quarantine flag at start.
# Output: <out>/exFAT-Image-Builder-macos-<arch>-private.zip holding the
# folder "exFAT Image Builder" (the app, tools/, LICENCE.txt,
# THIRD_PARTY_NOTICES.md, README.txt), and its line in
# <out>/SHA256SUMS-macos-<arch>-private.txt.
set -euo pipefail

APP_ZIP=""; PRIVATE_TOOLS=""; OUT_DIR=""; WITH_WINE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --app-zip) APP_ZIP="$2"; shift 2 ;;
        --private-tools) PRIVATE_TOOLS="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --with-wine) WITH_WINE=1; shift ;;
        -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done
die() { echo "ERROR: $*" >&2; exit 1; }
[ -f "$APP_ZIP" ] || die "--app-zip <exFAT-Image-Builder-macos-<arch>.app.zip> is required"
[ -d "$PRIVATE_TOOLS" ] || die "--private-tools <dir> is required"
HERE="$(cd "$(dirname "$0")" && pwd)"
NATIVE="$(cd "$HERE/.." && pwd)"
REPO="$(cd "$NATIVE/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO/dist-private-unix}"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
APP_ZIP="$(cd "$(dirname "$APP_ZIP")" && pwd)/$(basename "$APP_ZIP")"
PRIVATE_TOOLS="$(cd "$PRIVATE_TOOLS" && pwd)"
NAME="$(basename "$APP_ZIP" .app.zip)"
case "$NAME" in exFAT-Image-Builder-macos-arm64|exFAT-Image-Builder-macos-x86_64) ;; *) die "Not a macOS app zip of this project: $(basename "$APP_ZIP")" ;; esac
[ -f "$PRIVATE_TOOLS/fpkg-cli/fpkg-cli" ] || die "$PRIVATE_TOOLS/fpkg-cli/fpkg-cli is missing (the macOS fpkg-cli)"
if [ "$WITH_WINE" = 1 ]; then
    [ -x "$PRIVATE_TOOLS/wine/bin/wine" ] || die "--with-wine: $PRIVATE_TOOLS/wine/bin/wine is missing or not executable"
fi

sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }

work="$(mktemp -d "${TMPDIR:-/tmp}/fw-private-macos-XXXXXX")"
trap 'rm -rf "$work"' EXIT
top="$work/exFAT Image Builder"
mkdir -p "$top"
echo "== App from $(basename "$APP_ZIP")"
unzip -q "$APP_ZIP" -d "$top"
[ -d "$top/exFAT Image Builder.app/Contents/MacOS" ] || die "The zip holds no exFAT Image Builder.app"
echo "== Tools from $PRIVATE_TOOLS"
mkdir -p "$top/tools"
for item in "$PRIVATE_TOOLS"/* "$PRIVATE_TOOLS"/.[!.]*; do
    [ -e "$item" ] || [ -L "$item" ] || continue
    if [ "$(basename "$item")" = wine ] && [ "$WITH_WINE" != 1 ]; then
        echo "   wine/ left out: the app downloads it once (--with-wine keeps it)"
        continue
    fi
    cp -a "$item" "$top/tools/"
done
chmod +x "$top/tools/fpkg-cli/fpkg-cli"
python3 "$HERE/private-notices.py" "$NATIVE/packaging" "$top" "$top/tools" || die "Could not write the private notices"
cat > "$top/README.txt" <<'TXT'
exFAT Image Builder for macOS (private edition)
================================================

Keep "exFAT Image Builder.app" and the "tools" folder together, in the same
folder: the app finds Sony's Publishing Tools and fpkg-cli there. To install,
move this whole folder (for example into Applications).

Wine, which runs Sony's tools on a Mac, is not in this download. The first
time you build an FPKG package the app offers to download it, once (about
64 MB from the project's GitHub release, checked before use; or Settings >
Tools > Download Wine). Wine is free software under the LGPL 2.1; its source
is at https://gitlab.winehq.org/wine/wine.

The first time, macOS refuses to open the app because it is not signed by
Apple: open it once, then go to System Settings > Privacy & Security and click
"Open Anyway". On Apple Silicon Macs, FPKG builds need Rosetta 2 for Wine
(macOS offers to install it, or in Terminal: softwareupdate --install-rosetta).

LICENCE.txt and THIRD_PARTY_NOTICES.md list what this edition carries.
TXT
out="$OUT_DIR/$NAME-private.zip"
rm -f "$out"
# -y keeps symbolic links (the app's; Wine's with --with-wine) as links; modes are kept.
(cd "$work" && zip -qry -X "$out" "exFAT Image Builder")
printf '%s  %s\n' "$(sha256 "$out")" "$(basename "$out")" > "$OUT_DIR/SHA256SUMS-${NAME#exFAT-Image-Builder-}-private.txt"
echo "   $out ($(du -h "$out" | cut -f1))"
