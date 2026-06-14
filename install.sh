#!/bin/sh
# wayrdp installer. Builds a release binary (no sanitizers, no diagnostic modes)
# and installs the binary, PAM service, udev rule, systemd *user* service and a
# default config. System files use sudo; user files go in $HOME.
#
#   PREFIX=/usr/local ./install.sh        # default
#   PREFIX=$HOME/.local ./install.sh      # rootless-ish (still needs sudo for PAM/udev)
set -eu

PREFIX="${PREFIX:-/usr/local}"
SUDO="${SUDO:-sudo}"
SRC_DIR=$(cd "$(dirname "$0")" && pwd)
cd "$SRC_DIR"

echo ">> Building wayrdp (release: WAYRDP_DIAGNOSTICS=OFF)..."
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DWAYRDP_DIAGNOSTICS=OFF >/dev/null
cmake --build build-release

echo ">> Installing binary to $PREFIX/bin (sudo)..."
$SUDO install -Dm755 build-release/wayrdp "$PREFIX/bin/wayrdp"

echo ">> Installing PAM service /etc/pam.d/wayrdp (sudo)..."
$SUDO install -Dm644 packaging/pam.d/wayrdp /etc/pam.d/wayrdp

echo ">> Installing udev rule for /dev/uinput (sudo)..."
$SUDO install -Dm644 packaging/udev/99-wayrdp-uinput.rules \
	/etc/udev/rules.d/99-wayrdp-uinput.rules
$SUDO udevadm control --reload-rules || true
$SUDO udevadm trigger /dev/uinput || true

echo ">> Adding '$USER' to the 'input' group (sudo)..."
$SUDO usermod -aG input "$USER"

echo ">> Installing systemd user service..."
mkdir -p "$HOME/.config/systemd/user"
sed "s|^ExecStart=.*|ExecStart=$PREFIX/bin/wayrdp|" packaging/systemd/wayrdp.service \
	> "$HOME/.config/systemd/user/wayrdp.service"

echo ">> Installing default config (if absent)..."
mkdir -p "$HOME/.config/wayrdp"
if [ ! -f "$HOME/.config/wayrdp/wayrdp.conf" ]; then
	cp packaging/wayrdp.conf.example "$HOME/.config/wayrdp/wayrdp.conf"
fi

cat <<EOF

wayrdp installed. Next steps:
  1. Log out and back in (or run 'newgrp input') so input-group access applies.
  2. Edit ~/.config/wayrdp/wayrdp.conf as needed.
  3. Enable the service:
       systemctl --user daemon-reload
       systemctl --user enable --now wayrdp
  4. First run pops a one-time screen-share consent dialog; after that it is silent.
EOF
