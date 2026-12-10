#!/usr/bin/env bash
# Build the Stage 4 virtual board binary from an isolated copy of the sketch.
# Never includes firmware/04_trip_logger/secrets.h.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
build="$here/build"

if [ -n "${CXX:-}" ]; then cxx=($CXX)
elif command -v g++ >/dev/null 2>&1; then cxx=(g++)
elif command -v clang++ >/dev/null 2>&1; then cxx=(clang++)
elif "${PYTHON:-python}" -m ziglang version >/dev/null 2>&1; then cxx=("${PYTHON:-python}" -m ziglang c++)
elif command -v python3 >/dev/null 2>&1 && python3 -m ziglang version >/dev/null 2>&1; then cxx=(python3 -m ziglang c++)
else
    echo "No C++ compiler found: set CXX, install g++/clang++, or pip install ziglang" >&2
    exit 2
fi

rm -rf "$build/sketch" "$build/stubs"
mkdir -p "$build/sketch" "$build/stubs"

# Copy Stage 4 sources excluding any local secrets.h or generated firmware_version.h.
for f in "$root/firmware/04_trip_logger/"*.ino \
         "$root/firmware/04_trip_logger/"*.h \
         "$root/firmware/04_trip_logger/"*.cpp; do
    [ -f "$f" ] || continue
    base="$(basename "$f")"
    if [ "$base" = "secrets.h" ] || [ "$base" = "firmware_version.h" ]; then
        continue
    fi
    cp "$f" "$build/sketch/$base"
done

# Supply emulator settings header as secrets.h inside the isolated sketch copy.
cp "$here/board/emu_secrets.h" "$build/sketch/secrets.h"

tinygps="${TINYGPS_DIR:-$HOME/Documents/Arduino/libraries/TinyGPSPlus/src}"
use_tinygps=0
if [ -f "$tinygps/TinyGPS++.cpp" ]; then
    use_tinygps=1
fi

for header in "$root/firmware/host_test/stubs/"*.h; do
    base="$(basename "$header")"
    if [ "$use_tinygps" = "1" ] && [ "$base" = "TinyGPSPlus.h" ]; then
        continue
    fi
    cp "$header" "$build/stubs/$base"
done

flags=(-UNDEBUG -include "$root/firmware/host_test/assertions_enabled.h" -std=gnu++20 -O1 -Wall -Wextra -Werror -pthread -DJOURNAL_HOST_TEST '-DFIRMWARE_VERSION_BASE="emu-local"')
incs=(-I"$build/stubs" -I"$build/sketch" -I"$root/firmware/host_test/display_stubs" -I"$here/board")
extra_objs=()

if [ "$use_tinygps" = "1" ]; then
    flags+=(-DARDUINO=100)
    incs=(-isystem "$tinygps" "${incs[@]}")
    printf '#include <TinyGPS++.cpp>\n' > "$build/tinygps_library.cpp"
    "${cxx[@]}" "${flags[@]}" "${incs[@]}" -c "$build/tinygps_library.cpp" -o "$build/tinygps_library.o"
    extra_objs+=("$build/tinygps_library.o")
else
    echo "WARNING: TinyGPSPlus not found (set TINYGPS_DIR to its src/ folder); building with stub TinyGPSPlus." >&2
fi

out="$build/board"
syslibs=()
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        out="$build/board.exe"
        syslibs=(-lws2_32)
        ;;
esac

board_srcs=()
for src in "$here/board/"*.cpp; do
    [ -f "$src" ] && board_srcs+=("$src")
done

"${cxx[@]}" "${flags[@]}" "${incs[@]}" \
    "${board_srcs[@]}" \
    "$build/sketch/event_log.cpp" \
    "${extra_objs[@]}" \
    "${syslibs[@]}" \
    -o "$out"

echo "Built $out"
