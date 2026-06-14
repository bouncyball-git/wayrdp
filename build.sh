#!/bin/sh
# Configure (via configure.sh) and build wayrdp in one or more modes.
# Each mode builds in its own build/<mode>/ dir.
set -eu

usage() {
	cat <<'EOF'
Configure and build wayrdp in one or more modes.

  ./build.sh [debug] [release] [asan] [lsan] [fuzz] [--clean]

  debug    (default) -O0 -g, diagnostics on             -> build/debug/wayrdp
  release  optimized, no diagnostic test modes (NVENC)  -> build/release/wayrdp
  asan     AddressSanitizer + UBSan (NVENC -> x264)     -> build/asan/wayrdp
  lsan     LeakSanitizer (run with LSAN_OPTIONS=...)    -> build/lsan/wayrdp
  fuzz     libFuzzer parser harnesses (needs clang)     -> build/fuzz/

Several modes build in sequence: e.g. ./build.sh debug asan lsan
EOF
}

# Collect the mode list (for the build step); --help is handled here, while
# --clean / arg validation / the CMake flags are all configure.sh's job.
MODES=""
for a in "$@"; do
	case "$a" in
		debug | release | asan | lsan | fuzz)
			case " $MODES " in *" $a "*) ;; *) MODES="$MODES $a" ;; esac ;;
		-h | --help) usage; exit 0 ;;
		*) ;; # --clean and any unknown args are validated by configure.sh
	esac
done
[ -n "$MODES" ] || MODES=debug

cd "$(dirname "$0")"
./configure.sh "$@" # configure each mode (also validates args, handles --clean)

jobs=$(nproc 2>/dev/null || echo 4)
for m in $MODES; do
	cmake --build "build/$m" -j"$jobs"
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
