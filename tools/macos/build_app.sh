#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build a standalone "ATSC TV.app" for Apple silicon Macs (M1 or later).
#
#   tools/macos/build_app.sh [options]
#
#     --no-ac4     leave out the AC-4 audio decoder (ATSC 3.0 channels go silent)
#     --dmg        also make a disk image
#     --install    copy the finished app to /Applications
#     --no-brew    don't install missing Homebrew packages, use what is there
#     --clean      start from an empty build directory
#
# It installs the build dependencies with Homebrew, builds ATSC TV, copies
# every library the app needs into it (tools/macos/bundle_dylibs.py), signs it
# ad hoc, makes sure it runs without loading anything from Homebrew, and
# leaves dist/ATSC TV.app and dist/ATSC-TV-<version>-macos-arm64.zip.
set -euo pipefail

AC4=ON DMG=0 INSTALL=0 BREW_INSTALL=1 CLEAN=0
for a in "$@"; do
  case "$a" in
    --ac4) AC4=ON ;;
    --no-ac4) AC4=OFF ;;
    --dmg) DMG=1 ;;
    --install) INSTALL=1 ;;
    --no-brew) BREW_INSTALL=0 ;;
    --clean) CLEAN=1 ;;
    -h|--help) sed -n '3,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option: $a (try --help)" >&2; exit 2 ;;
  esac
done

say()  { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
note() { printf '    %s\n' "$*"; }
die()  { printf '\n\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$(cd "$HERE/../.." && pwd)"
BUILD="$SRC/build-macos"
DIST="$SRC/dist"
NAME="ATSC TV"

# ---- 1. this Mac --------------------------------------------------------------
[ "$(uname -s)" = Darwin ] || die "this script builds the Mac app; run it on a Mac"
if [ "$(sysctl -in sysctl.proc_translated 2>/dev/null)" = 1 ]; then
  die "this Terminal is running under Rosetta (Intel emulation). Quit it, untick \"Open using Rosetta\" in its Get Info window, and run the script again"
fi
[ "$(uname -m)" = arm64 ] || die "this script is for Apple silicon Macs (this one reports $(uname -m))"
if ! xcode-select -p >/dev/null 2>&1; then
  xcode-select --install >/dev/null 2>&1 || true
  die "the Xcode Command Line Tools are needed and are being installed; run this script again when that finishes"
fi
MACOS_MAJOR="$(sw_vers -productVersion | cut -d. -f1)"

# ---- 2. Homebrew and the libraries ------------------------------------------
BREW="$(command -v brew || true)"
[ -n "$BREW" ] || BREW=/opt/homebrew/bin/brew
[ -x "$BREW" ] || die "Homebrew is needed: install it from https://brew.sh, then run this script again"
eval "$("$BREW" shellenv)"
PREFIX="$(brew --prefix)"
[ "$PREFIX" = /opt/homebrew ] || note "Homebrew is in $PREFIX rather than /opt/homebrew; carrying on"

# sdl2 is Homebrew's name for sdl2-compat, SDL2 on top of SDL3
FORMULAE="cmake pkgconf sdl2 mpv airspy"
MISSING=""
for f in $FORMULAE; do
  if [ "$f" = pkgconf ] && command -v pkg-config >/dev/null 2>&1; then continue; fi
  brew list --formula "$f" >/dev/null 2>&1 || MISSING="$MISSING $f"
done
if [ -n "$MISSING" ]; then
  if [ "$BREW_INSTALL" = 1 ]; then
    say "Installing with Homebrew:$MISSING"
    # shellcheck disable=SC2086
    brew install $MISSING
  else
    die "missing Homebrew packages:$MISSING (brew install$MISSING)"
  fi
fi
# Homebrew keeps some of mpv's dependencies (libarchive, openssl@3, ...)
# "keg-only", out of its pkg-config directory, but mpv.pc names them: add the
# pkg-config directories of everything these packages depend on, after the
# linked ones (as Homebrew's own build environment does)
DEPS="$(brew deps --installed --union mpv sdl2 airspy 2>/dev/null || true)"
[ -n "$DEPS" ] || DEPS="$(ls "$PREFIX/opt")"
PCP="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
for d in $DEPS; do
  for sub in lib share; do
    if [ -d "$PREFIX/opt/$d/$sub/pkgconfig" ]; then PCP="$PCP:$PREFIX/opt/$d/$sub/pkgconfig"; fi
  done
done
export PKG_CONFIG_PATH="${PKG_CONFIG_PATH:+$PKG_CONFIG_PATH:}$PCP"
for pc in mpv sdl2 libairspy; do
  pkg-config --exists "$pc" || die "pkg-config cannot find $pc: $(pkg-config --print-errors --exists "$pc" 2>&1 | head -3)"
done
note "libmpv $(pkg-config --modversion mpv), SDL $(pkg-config --modversion sdl2), libairspy $(pkg-config --modversion libairspy)"

# ---- 3. build ----------------------------------------------------------------
say "Building $NAME"
if [ "$CLEAN" = 1 ]; then rm -rf -- "$BUILD"; fi
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DATSCRX_NATIVE=OFF -DCMAKE_C_FLAGS="-mcpu=apple-m1" -DCMAKE_CXX_FLAGS="-mcpu=apple-m1" \
  -DATSCRX_AC4="$AC4" -DATSCRX_BUILD_APP=ON
cmake --build "$BUILD" -j "$(sysctl -n hw.ncpu)" --target atsctv atscrx
BUILT="$BUILD/$NAME.app"
[ -x "$BUILT/Contents/MacOS/$NAME" ] || die "the build did not produce $BUILT (look for \"ATSC TV app not built\" in the CMake output above)"

# ---- 4. make it self-contained -------------------------------------------------
say "Copying the libraries into the app"
mkdir -p "$DIST"
APP="$DIST/$NAME.app"
rm -rf -- "$APP"
ditto "$BUILT" "$APP"
EXE="$APP/Contents/MacOS/$NAME"
cp "$BUILD/atscrx" "$APP/Contents/MacOS/atscrx"   # the command-line receiver, for Terminal use
/usr/libexec/PlistBuddy -c "Set :LSMinimumSystemVersion $MACOS_MAJOR.0" "$APP/Contents/Info.plist"

# sdl2-compat finds SDL3 at run time (dlopen), first as libSDL3.dylib next to itself
ALSO=""
SDL2_LIB="$(otool -L "$EXE" | awk '/libSDL2/ { print $1; exit }')"
if [ -n "$SDL2_LIB" ] && grep -q "libSDL3" "$SDL2_LIB" 2>/dev/null; then
  SDL3_LIB="$(brew --prefix sdl3)/lib/libSDL3.dylib"
  [ -f "$SDL3_LIB" ] || die "sdl2-compat needs SDL3 but $SDL3_LIB is missing (brew install sdl3)"
  ALSO="$SDL3_LIB"
fi
PY="$(command -v python3 || echo /usr/bin/python3)"
"$PY" "$HERE/bundle_dylibs.py" "$APP" --exe "Contents/MacOS/$NAME" --exe Contents/MacOS/atscrx \
  ${ALSO:+--also "$ALSO"}
codesign --verify --deep --strict "$APP" || die "the app's signature does not verify"

# ---- 5. check it ---------------------------------------------------------------
say "Checking the app"
CHECK="$BUILD/check.log"
if ! DYLD_PRINT_LIBRARIES=1 "$EXE" --check >"$CHECK" 2>&1; then
  grep -v '^dyld' "$CHECK" || true
  die "the app's self-check failed (full log: $CHECK)"
fi
grep -v '^dyld' "$CHECK" | sed 's/^/    /' || true
if grep '^dyld' "$CHECK" | grep -F -e "$PREFIX/" -e "/usr/local/" >"$BUILD/outside.log"; then
  cat "$BUILD/outside.log"
  die "the app still loads libraries from outside itself (listed above)"
fi
note "loads $(grep -c '^dyld' "$CHECK") images, none from Homebrew"
DYLD_PRINT_LIBRARIES=1 "$APP/Contents/MacOS/atscrx" -h >"$BUILD/check-cli.log" 2>&1 || die "atscrx inside the app does not start"
if grep '^dyld' "$BUILD/check-cli.log" | grep -q -F -e "$PREFIX/" -e "/usr/local/"; then
  die "atscrx inside the app loads libraries from Homebrew"
fi

# open the window for a few seconds (no tuner, scratch settings) and take a picture
SMOKE="$BUILD/smoke"
rm -rf -- "$SMOKE"
mkdir -p "$SMOKE/config" "$SMOKE/channels"
printf 'wait 3\nshot %s\nwait 0.5\nquit\n' "$SMOKE/window.png" >"$SMOKE/script.txt"
note "opening the app window for a few seconds..."
ATSCTV_CONFIG_DIR="$SMOKE/config" "$EXE" --virtual "$SMOKE/channels" --null-audio \
  --windowed 1280 720 --autotest "$SMOKE/script.txt" >"$SMOKE/log.txt" 2>&1 &
PID=$!
i=0
while kill -0 "$PID" 2>/dev/null && [ "$i" -lt 40 ]; do sleep 0.5; i=$((i + 1)); done
if kill -0 "$PID" 2>/dev/null; then
  kill "$PID" 2>/dev/null || true
  die "the app did not quit by itself during the window test (log: $SMOKE/log.txt)"
fi
wait "$PID" || die "the app failed during the window test (log: $SMOKE/log.txt)"
[ -s "$SMOKE/window.png" ] || die "the window test produced no picture (log: $SMOKE/log.txt)"
note "window test passed (picture: $SMOKE/window.png)"

# ---- 6. package ------------------------------------------------------------------
say "Packaging"
VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP/Contents/Info.plist")"
ZIP="$DIST/ATSC-TV-$VERSION-macos-arm64.zip"
rm -f -- "$ZIP"
ditto -c -k --keepParent "$APP" "$ZIP"
if [ "$DMG" = 1 ]; then
  STAGE="$BUILD/dmg"
  rm -rf -- "$STAGE"
  mkdir -p "$STAGE"
  ditto "$APP" "$STAGE/$NAME.app"
  ln -s /Applications "$STAGE/Applications"
  DMGFILE="$DIST/ATSC-TV-$VERSION-macos-arm64.dmg"
  rm -f -- "$DMGFILE"
  hdiutil create -quiet -volname "$NAME" -srcfolder "$STAGE" -ov -format UDZO "$DMGFILE"
  rm -rf -- "$STAGE"
fi
if [ "$INSTALL" = 1 ]; then
  rm -rf -- "/Applications/$NAME.app"
  ditto "$APP" "/Applications/$NAME.app"
fi

say "Done"
note "$APP ($(du -sh "$APP" | cut -f1 | tr -d ' '))"
note "$ZIP"
[ "$DMG" = 1 ] && note "$DMGFILE"
[ "$INSTALL" = 1 ] && note "installed in /Applications"
[ "$AC4" = ON ] || note "built without the AC-4 decoder: ATSC 3.0 channels that use AC-4 will be silent"
note "To use it on another Mac, see \"Copying the app to another Mac\" in README.md"
