#!/bin/sh
# Configure wayrdp build(s) WITHOUT building. Each mode gets its own build/<mode>/.
# build.sh calls this for the configure step, so the CMake flags live here only.
set -eu

usage() {
	cat <<'EOF'
Configure wayrdp build(s) without building.

  ./configure.sh [debug] [release] [asan] [lsan] [fuzz] [--clean]

  debug    (default) -O0 -g, diagnostics on     -> build/debug/
  release  optimized, no diagnostic test modes  -> build/release/
  asan     AddressSanitizer + UBSan             -> build/asan/
  lsan     LeakSanitizer                         -> build/lsan/
  fuzz     libFuzzer parser harnesses (clang)    -> build/fuzz/

Several modes configure in sequence: e.g. ./configure.sh debug asan
EOF
}

MODES=""
CLEAN=0
for a in "$@"; do
	case "$a" in
		debug | release | asan | lsan | fuzz)
			case " $MODES " in *" $a "*) ;; *) MODES="$MODES $a" ;; esac ;;
		--clean) CLEAN=1 ;;
		-h | --help) usage; exit 0 ;;
		*) echo "configure.sh: unknown arg '$a' (try --help)" >&2; exit 1 ;;
	esac
done
[ -n "$MODES" ] || MODES=debug

cd "$(dirname "$0")"

configure_one() {
	mode=$1
	dir="build/$mode"
	[ "$CLEAN" = 1 ] && rm -rf "$dir"
	case "$mode" in
		debug)   cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=none    -DWAYRDP_DIAGNOSTICS=ON  -DWAYRDP_VERSION_SUFFIX=-dev ;;
		release) cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Release -DWAYRDP_SANITIZE=none    -DWAYRDP_DIAGNOSTICS=OFF -DWAYRDP_VERSION_SUFFIX= ;;
		asan)    cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=address -DWAYRDP_DIAGNOSTICS=ON  -DWAYRDP_VERSION_SUFFIX=-dev ;;
		lsan)    cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug   -DWAYRDP_SANITIZE=leak    -DWAYRDP_DIAGNOSTICS=ON  -DWAYRDP_VERSION_SUFFIX=-dev ;;
		fuzz)    CC="${CC:-clang}" cmake -S . -B "$dir" -DWAYRDP_FUZZ=ON ;;
	esac
}

for m in $MODES; do
	configure_one "$m"
done

# Point the root compile_commands.json at a configured build so clangd works.
# Prefer a diagnostics-on build (clangd then sees all code, incl. the test modes);
# skip fuzz (its DB only covers the parser harnesses).
for pref in debug asan lsan release; do
	case " $MODES " in
		*" $pref "*)
			if [ -f "build/$pref/compile_commands.json" ]; then
				ln -sf "build/$pref/compile_commands.json" compile_commands.json
				break
			fi ;;
	esac
done

echo
for m in $MODES; do
	echo "Configured build/$m/  (build with: cmake --build build/$m -j)"
done
[ -L compile_commands.json ] && echo "clangd: compile_commands.json -> $(readlink compile_commands.json)"
