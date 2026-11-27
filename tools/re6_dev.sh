#!/usr/bin/env bash
# RE6 dev loop on the tablet: build -> install (own package, beside the user's apps) -> configure -> start -> log.
#   tools/re6_dev.sh build     build the APK (debuggable) as com.re6port.dev
#   tools/re6_dev.sh install   install it, give it file access, write the folder settings (skips the start screen)
#   tools/re6_dev.sh run [s]   stop, start, wait s seconds (default 40), pull log.txt to build/re6_log.txt
#   tools/re6_dev.sh all [s]   the three
# Game files on the tablet: /sdcard/RE6Port/game/{exefs,romfs}; data (saves, cache, log, ini): /sdcard/RE6Port/data
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ADB="${ADB:-adb}"  # (ADB=<path> if adb is not on the PATH; ANDROID_SERIAL=<serial> with several devices)
PKG=com.re6port.dev
GAME=/sdcard/RE6Port/game
DATA=/sdcard/RE6Port/data
APK="$ROOT/build/re6port-dev.apk"
# t SECONDS cmd...: run with a time limit (macOS has no timeout(1)); a stuck adb call must not block the loop
t() { perl -e 'alarm shift; exec @ARGV' "$@"; }

build() {
  # (an env.sh of your own that sets the Android SDK/NDK and Java, if you keep one; else ANDROID_HOME must be set)
  if [ -f "${RE6_ENV:-$HOME/android-build/env.sh}" ]; then . "${RE6_ENV:-$HOME/android-build/env.sh}"; fi
  DEV_SHOW_WHEN_LOCKED=1 ANDROID_HOME="${ANDROID_HOME:-$HOME/android-build/sdk}" PACKAGE=$PKG LABEL="RE6 port (dev)" APK_OUT="$APK" bash "$ROOT/tools/build_apk.sh"
}

install() {
  "$ADB" install -r "$APK"
  "$ADB" shell appops set --uid $PKG MANAGE_EXTERNAL_STORAGE allow
  "$ADB" shell mkdir -p $DATA
  local rutas
  rutas="$(mktemp)"
  printf '# Written by tools/re6_dev.sh\nexefs=%s/exefs\nromfs=%s/romfs\n' $GAME $GAME > "$rutas"
  "$ADB" push "$rutas" $DATA/rutas.txt > /dev/null
  rm -f "$rutas"
  "$ADB" shell "run-as $PKG sh -c 'mkdir -p files && echo $DATA > files/carpeta.txt && echo $GAME > files/game_folder.txt && rm -f files/ultimo_arranque.txt'"
}

run() {
  local secs="${1:-40}"
  t 30 "$ADB" shell am force-stop $PKG
  "$ADB" shell rm -f $DATA/log.txt
  "$ADB" logcat -c
  "$ADB" shell input keyevent KEYCODE_WAKEUP
  "$ADB" shell am start -n $PKG/io.github.iamwilmar.mhriseport.SetupActivity > /dev/null
  sleep "$secs"
  t 60 "$ADB" pull $DATA/log.txt "$ROOT/build/re6_log.txt" > /dev/null 2>&1 || echo "(no log.txt yet)"
  t 30 "$ADB" logcat -d -b crash > "$ROOT/build/re6_crash.txt" 2>/dev/null || true
  t 30 "$ADB" exec-out screencap -p > "$ROOT/build/re6_screen.png" || true
  wc -l "$ROOT/build/re6_log.txt" 2>/dev/null || true
}

case "${1:-all}" in
  build) build ;;
  install) install ;;
  run) run "${2:-40}" ;;
  all) build && install && run "${2:-40}" ;;
esac
