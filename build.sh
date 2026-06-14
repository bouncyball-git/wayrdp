#!/bin/sh
# Build wayrdp in one or more modes, each in its own build/<mode>/ dir.
#
#   ./build.sh [debug] [release] [asan] [lsan] [fuzz] [--clean]
#
#   debug    (default) -O0 -g, diagnostics on             -> build/debug/wayrdp
#   release  optimized, no diagnostic test modes (NVENC)  -> build/release/wayrdp
#   asan     AddressSanitizer + UBSan (NVENC -> x264)     -> build/asan/wayrdp
#   lsan     LeakSanitizer (run with LSAN_OPTIONS=...)    -> build/lsan/wayrdp
#   fuzz     libFuzzer parser harnesses (needs clang)     -> build/fuzz/
#
# Several modes build sequentially: e.g. ./build.sh debug asan lsan
set -eu

MODES=""
CLEAN=0
for a in "$@"; do
	case "$a" in
		debug | release | asan | lsan | fuzz)
			case " $MODES " in *" $a "*) ;; *) MODES="$MODES $a" ;; esac ;;
		--clean) CLEAN=1 ;;
		-h | --help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "build.sh: unknown arg '$a' (try --help)" >&2; exit 1 ;;
	esac
done
[ -n "$MODES" ] || MODES=debug

cd "$(dirname "$0")"
jobs=$(nproc 2>/dev/null || echo 4)

build_one() {
	mode=$1
	dir="build/$mode"
	[ "$CLEAN" = 1 ] && rm -rf "$dir"
	case "$mode" in
		debug)   cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=none    -DWAYRDP_DIAGNOSTICS=ON ;;
		release) cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Release -DWAYRDP_SANITIZE=none    -DWAYRDP_DIAGNOSTICS=OFF ;;
		asan)    cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=address -DWAYRDP_DIAGNOSTICS=ON ;;
		lsan)    cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=leak    -DWAYRDP_DIAGNOSTICS=ON ;;
		fuzz)    CC="${CC:-clang}" cmake -S . -B "$dir" -DWAYRDP_FUZZ=ON ;;
	esac
	cmake --build "$dir" -j"$jobs"
}

for m in $MODES; do
	build_one "$m"
done

echo
for m in $MODES; do
	if [ "$m" = fuzz ]; then
		echo "Built build/fuzz/ (fuzz_config, fuzz_kscreen)"
	else
		echo "Built build/$m/wayrdp  [$m]"
	fi
done
[ "${MODES#*lsan}" != "$MODES" ] && echo "(lsan: run with LSAN_OPTIONS=suppressions=lsan.supp)"
exit 0
