#!/bin/sh
# Configure (via configure.sh) and build wayrdp in one or more modes.
# Each mode builds in its own build/<mode>/ dir.
set -eu

usage() {
	cat <<'EOF'
Configure and build wayrdp in one or more modes.

  ./build.sh [debug] [release] [asan] [lsan] [fuzz] [--clean]
  ./build.sh pkg

  debug    (default) -O0 -g, diagnostics on             -> build/debug/wayrdp
  release  optimized, no diagnostic test modes (NVENC)  -> build/release/wayrdp
  asan     AddressSanitizer + UBSan (NVENC -> x264)     -> build/asan/wayrdp
  lsan     LeakSanitizer (run with LSAN_OPTIONS=...)    -> build/lsan/wayrdp
  fuzz     libFuzzer parser harnesses (needs clang)     -> build/fuzz/
  pkg      build an Arch package via makepkg            -> packaging/arch/*.pkg.tar.zst

Several modes build in sequence: e.g. ./build.sh debug asan lsan
EOF
}

# 'pkg' is special — it builds an Arch package via makepkg, not a CMake mode.
for a in "$@"; do
	[ "$a" = pkg ] || continue
	cd "$(dirname "$0")"
	command -v makepkg >/dev/null 2>&1 ||
		{ echo "build.sh: makepkg not found (install base-devel)" >&2; exit 1; }
	echo ">> Building Arch package (packaging/arch/PKGBUILD)..."
	( cd packaging/arch && makepkg -f )
	echo
	echo "Package(s):"
	if ls packaging/arch/*.pkg.tar.* >/dev/null 2>&1; then
		ls -1 packaging/arch/*.pkg.tar.*
		echo "Install with: sudo pacman -U <file>"
	else
		echo "(none produced — check makepkg output above)"
	fi
	exit 0
done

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
