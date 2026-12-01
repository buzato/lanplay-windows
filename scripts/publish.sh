#!/bin/bash
# Publishes a new LANPlay for Windows; every installed copy picks it up by itself.
#   scripts/publish.sh "O que mudou nesta versão"
# Builds with the next build number (BUILDNUMBER) and writes the manifest latest.json with the
# files' SHA-256, signed with the key in ~/.config/lanplay/update-signing-key.pem (ECDSA P-256;
# keep a backup of it: without it no update can be published, and copies installed would need a
# manual reinstall).
# When the GitHub repository ($LANPLAY_GITHUB_REPO, buzato/lanplay-windows) is public, the files,
# a zip for new installs and the manifest go to a GitHub release "b<n>"; otherwise the files go to
# R2 under windows/builds/<n>/. The manifest always goes to R2 too, where older builds look.
set -euo pipefail
cd "$(dirname "$0")/.."
NOTES=${1:-}
KEY=${LANPLAY_UPDATE_KEY:-$HOME/.config/lanplay/update-signing-key.pem}
BUCKET=lanplay-updates
REPO=${LANPLAY_GITHUB_REPO:-buzato/lanplay-windows}
GITHUB=0
[ "$(gh repo view "$REPO" --json visibility -q .visibility 2>/dev/null || true)" = PUBLIC ] && GITHUB=1
OPENSSL=/opt/homebrew/opt/openssl@3/bin/openssl
[ -f "$KEY" ] || { echo "Falta a chave de assinatura em $KEY"; exit 1; }

# AGPL: a published build must come from the pinned, pushed LANPlay submodule.
[ -z "$(git -C lanplay status --porcelain)" ] || { echo "O submódulo lanplay/ tem mudanças sem commit"; exit 1; }
case "$(git submodule status lanplay)" in " "*) ;; *) echo "O submódulo lanplay/ não está no commit registrado: faça commit dele"; exit 1;; esac
git -C lanplay fetch -q origin
[ -n "$(git -C lanplay branch -r --contains HEAD)" ] || { echo "O commit do submódulo lanplay/ não está no GitHub"; exit 1; }
[ "${LANPLAY_DIR:-$PWD/lanplay}" = "$PWD/lanplay" ] || { echo "Publique sem LANPLAY_DIR (só o submódulo)"; exit 1; }
scripts/build-deps.sh

VERSION=$(cat VERSION)
BUILD=$(( $(cat BUILDNUMBER) + 1 ))
echo "Publicando LANPlay $VERSION (build $BUILD) $([ $GITHUB = 1 ] && echo "no GitHub ($REPO)" || echo "no R2")"
LP_BUILD=$BUILD LP_VERSION=$VERSION scripts/build.sh
# The unstripped exe of every published build: turns a crash's "LANPlay.exe+0x1234" into a line.
mkdir -p "symbols/$BUILD" && cp build/LANPlay.exe "symbols/$BUILD/LANPlay.exe"

OUT=build/publish
rm -rf "$OUT" && mkdir -p "$OUT"
FILES=(LANPlay.exe SDL3.dll WebView2Loader.dll)
entries=""
for f in "${FILES[@]}"; do
  sum=$(shasum -a 256 "dist/LANPlay/$f" | cut -d' ' -f1)
  size=$(stat -f%z "dist/LANPlay/$f")
  if [ $GITHUB = 1 ]; then
    url="https://github.com/$REPO/releases/download/b$BUILD/$f"
  else
    cf r2 objects put "windows/builds/$BUILD/$f" --bucket-name "$BUCKET" --content-type application/octet-stream \
      --file "dist/LANPlay/$f" >/dev/null
    url="builds/$BUILD/$f"
  fi
  entries+="${entries:+,}{\"name\":\"$f\",\"url\":\"$url\",\"sha256\":\"$sum\",\"size\":$size}"
done
python3 - "$VERSION" "$BUILD" "$NOTES" "$entries" >"$OUT/latest.json" <<'EOF'
import json, sys
version, build, notes, entries = sys.argv[1], int(sys.argv[2]), sys.argv[3], json.loads("[" + sys.argv[4] + "]")
print(json.dumps({"version": version, "build": build, "notes": notes, "files": entries}, ensure_ascii=False))
EOF
"$OPENSSL" dgst -sha256 -sign "$KEY" -out "$OUT/latest.sig" "$OUT/latest.json"
# Checked with the public key the app carries before anything is published.
"$OPENSSL" dgst -sha256 -verify src/update-public-key.pem -signature "$OUT/latest.sig" "$OUT/latest.json" >/dev/null

if [ $GITHUB = 1 ]; then
  ZIP="$OUT/LANPlay-$VERSION-windows.zip"
  (cd dist && zip -qr "../$ZIP" LANPlay)
  assets=("$ZIP" "$OUT/latest.json" "$OUT/latest.sig")
  for f in "${FILES[@]}"; do assets+=("dist/LANPlay/$f"); done
  # One call: gh uploads every asset to a draft and publishes it at the end, so "latest" never
  # points at a release without its manifest.
  gh release create "b$BUILD" --repo "$REPO" --target "$(git rev-parse HEAD)" --title "LANPlay $VERSION (build $BUILD)" \
    --notes "${NOTES:-Atualização.}" "${assets[@]}" >/dev/null
  echo "$BUILD" > BUILDNUMBER # the tag now exists: never try this number again
fi

# The signature first: an app reading in between sees a mismatch and simply tries again later.
cf r2 objects put windows/latest.sig --bucket-name "$BUCKET" --content-type application/octet-stream \
  --file "$OUT/latest.sig" >/dev/null
cf r2 objects put windows/latest.json --bucket-name "$BUCKET" --content-type application/json \
  --file "$OUT/latest.json" >/dev/null
echo "$BUILD" > BUILDNUMBER
echo "Publicado: $VERSION (build $BUILD). Os LANPlay instalados baixam na próxima vez que abrirem."
