#!/bin/bash
# Attach lldb (platform mode, as Android Studio does) to the RE6 port (a debuggable build: tools/re6_dev.sh) and wait for
# a crash (catch.py: ART's own harmless faults are skipped). For a crash that leaves no crash.txt and no tombstone.
# Once per install, lldb-server into the app (it must run as the app):
#   adb push $ANDROID_HOME/ndk/28.2.13676358/toolchains/llvm/prebuilt/<host>/lib/clang/19/lib/linux/aarch64/lldb-server /data/local/tmp/
#   adb shell "run-as com.re6port.dev sh -c 'mkdir -p lldb/bin && cp /data/local/tmp/lldb-server lldb/bin/ && chmod 700 lldb/bin/lldb-server'"
# Then start the game, get to just before the crash, run this, and do what crashes it.
D=$(cd "$(dirname "$0")" && pwd)  # (results: crash_lldb.txt, lldb.log here)
ADB="${ADB:-adb}"
export ANDROID_SERIAL="${ANDROID_SERIAL:?set ANDROID_SERIAL to the device (adb devices)}"
B="${NDK_BIN:-$ANDROID_HOME/ndk/28.2.13676358/toolchains/llvm/prebuilt/$(uname -s | tr A-Z a-z)-x86_64/bin}"  # (NDK_BIN=<ndk>/toolchains/llvm/prebuilt/<host>/bin)
PID=$($ADB shell pidof com.re6port.dev | tr -d '\r')
[ -z "$PID" ] && { echo "game not running"; exit 1; }
export RE6_MAIN=$($ADB shell "grep -m1 'main en' /sdcard/RE6Port/data/log.txt" | sed -E 's/.*main en (0x[0-9a-f]+).*/\1/' | tr -d '\r')
export RE6_OUT=$D/crash_lldb.txt
echo "pid $PID main $RE6_MAIN"
$ADB shell -n -T "run-as com.re6port.dev ./lldb/bin/lldb-server platform --server --listen unix-abstract:///com.re6port.dev-lldb/platform.sock" < /dev/null > $D/server.log 2>&1 &
sleep 2
cd $D && $B/lldb.sh -b -o "command script import $D/catch.py" \
  -o "platform select remote-android" -o "platform connect unix-abstract-connect:///com.re6port.dev-lldb/platform.sock" \
  -o "process attach -p $PID" -o "catch" > $D/lldb.log 2>&1
echo "lldb finished"
