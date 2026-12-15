#!/usr/bin/env bash
# Builds and runs fi_test (fresh input) against a fake wajvio.dll.
set -euo pipefail
cd "$(dirname "$0")/.."
PY="${PY:-py}"; ZIG="$PY -m ziglang"
mkdir -p build/fakejv
$ZIG c++ -target x86_64-windows-gnu -O2 -std=c++17 -shared -o build/fakejv/wajvio.dll test/fake_wajvio.cpp
printf 'LIBRARY wajvio.dll\nEXPORTS\nWAJVBeginUpdate\nWAJVEndUpdateWait\nWAJVGetInput\nfjv_phys DATA\nfjv_delay_us DATA\nfjv_exchanges DATA\n' > build/fakejv/wajvio.def
$ZIG dlltool -m i386:x86-64 -d build/fakejv/wajvio.def -l build/fakejv/wajvio.lib
$ZIG c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/fakejv/fi_test.exe test/fi_test.cpp src/freshin.cpp build/fakejv/wajvio.lib -luser32
./build/fakejv/fi_test.exe
