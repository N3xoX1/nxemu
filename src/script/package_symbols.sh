#!/usr/bin/env bash
# Usage: package_symbols.sh <package name> [configuration]
# Packs the line tables of a build made with -DNXEMU_LINE_TABLES=ON. On Linux it also takes them out
# of the built files: run it before packaging those.
#
# To read an address of a crash report, such as "libnxemu-video.so+0x1234":
#   Linux: llvm-symbolizer --obj=libnxemu-video.so.debug 0x1234
#   macOS: atos -o libnxemu-video.dylib.dSYM/Contents/Resources/DWARF/libnxemu-video.dylib -offset 0x1234
set -euo pipefail

name="$1"
configuration="${2:-Release}"
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
mkdir -p package
symbols="$PWD/build/symbols/$name"

fail() {
    echo "$1" >&2
    exit 1
}

if [ "$(uname -s)" = Darwin ]; then
    app="bin/arm64/$configuration/NxEmu.app/Contents"
    files=("$app/MacOS/NxEmu" "$app"/Frameworks/modules/*/libnxemu-*)
else
    case "$(uname -m)" in
        x86_64) output="bin/x64/$configuration" ;;
        aarch64|arm64) output="bin/arm64/$configuration" ;;
        *) fail "Unsupported machine: $(uname -m)" ;;
    esac
    files=("$output/nxemu" "$output"/modules/*/libnxemu-*.so)
fi
[ "${#files[@]}" -eq 7 ] || fail "Expected the executable and six modules, found: ${files[*]}"
mkdir -p "$symbols"

for file in "${files[@]}"; do
    base="$(basename "$file")"
    if [ "$(uname -s)" = Darwin ]; then
        rm -rf "$symbols/$base.dSYM"
        dsymutil "$file" -o "$symbols/$base.dSYM"
        sections="$(dwarfdump --show-section-sizes "$symbols/$base.dSYM")"
    else
        debug="$symbols/$base.debug"
        sections="$(readelf -SW "$file")"
        if [[ "$sections" == *debug_line* ]]; then
            objcopy --only-keep-debug --compress-debug-sections=zlib "$file" "$debug"
            objcopy --strip-debug --remove-section=.gnu_debuglink --add-gnu-debuglink="$debug" "$file"
        fi
        # Not linked again since the last call: the file from that call still belongs to it.
        [ -s "$debug" ] || fail "$file has no line tables"
        # It has no contents for the other sections, which readelf complains about.
        sections="$(readelf -SW "$debug" 2>/dev/null)"
    fi
    [[ "$sections" == *debug_line* ]] || fail "No line tables for $file"
done

tar -C "$symbols" -czf "package/$name-symbols.tar.gz" .
ls -l "package/$name-symbols.tar.gz"
