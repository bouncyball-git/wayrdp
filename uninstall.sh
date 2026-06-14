#!/bin/sh
# Remove wayrdp installed by install.sh. Keeps your config and 'input' group
# membership (remove those manually if desired).
set -eu

PREFIX="${PREFIX:-/usr/local}"
SUDO="${SUDO:-sudo}"

echo ">> Stopping + disabling the user service..."
systemctl --user disable --now wayrdp 2>/dev/null || true
rm -f "$HOME/.config/systemd/user/wayrdp.service"
systemctl --user daemon-reload 2>/dev/null || true

echo ">> Removing system files (sudo)..."
$SUDO rm -f "$PREFIX/bin/wayrdp" \
	/etc/pam.d/wayrdp \
	/etc/udev/rules.d/99-wayrdp-uinput.rules
$SUDO udevadm control --reload-rules || true

cat <<EOF

wayrdp removed.
  - Config kept at ~/.config/wayrdp/ (delete manually if you want).
  - Your 'input' group membership was left in place (gpasswd -d $USER input to remove).
EOF
