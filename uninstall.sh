#!/bin/sh
# Remove wayrdp installed by install.sh. Keeps your config and 'input' group
# membership (remove those manually if desired). Does not unload the uinput
# module or delete the shared 'input' group — other software may rely on them.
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
	/etc/udev/rules.d/99-wayrdp-uinput.rules \
	/etc/modules-load.d/wayrdp-uinput.conf
$SUDO udevadm control --reload-rules || true

cat <<EOF

wayrdp removed.
  - Config kept at ~/.config/wayrdp/ (delete manually if you want).
  - The uinput udev rule and module-autoload were removed; /dev/uinput reverts to
    root-only on next reboot. The uinput module itself was left loaded.
  - Your 'input' group membership was left in place:
        $SUDO gpasswd -d $USER input    # to remove it
    The shared 'input' group itself was not deleted.
EOF
