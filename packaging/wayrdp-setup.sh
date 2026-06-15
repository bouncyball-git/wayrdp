#!/bin/sh
# Per-user setup for wayrdp — run ONCE after installing the package, as your
# normal user (NOT with sudo). It:
#   - adds you to the 'input' group (so wayrdp can open /dev/uinput),
#   - installs a default ~/.config/wayrdp/wayrdp.conf (if absent),
#   - optionally sets an NLA password (enables Network Level Authentication),
#   - optionally enables + starts the per-user systemd service.
# The package's post_install already installed the udev rule + module autoload
# and ensured the 'input' group exists, so this only covers the per-user bits.
set -eu

SUDO="${SUDO:-sudo}"

if [ "$(id -u)" -eq 0 ]; then
	echo "Run wayrdp-setup as your normal user, not as root/sudo." >&2
	exit 1
fi

NEED_REBOOT=0

# 1. 'input' group membership (for /dev/uinput access).
if id -nG "$USER" | tr ' ' '\n' | grep -qx input; then
	echo ">> '$USER' is already in the 'input' group."
else
	echo ">> Adding '$USER' to the 'input' group (sudo)..."
	$SUDO usermod -aG input "$USER"
	NEED_REBOOT=1
fi

# 2. Default config (never overwrite an existing one).
mkdir -p "$HOME/.config/wayrdp"
if [ -f "$HOME/.config/wayrdp/wayrdp.conf" ]; then
	echo ">> Keeping existing ~/.config/wayrdp/wayrdp.conf"
else
	cp /usr/share/wayrdp/wayrdp.conf.example "$HOME/.config/wayrdp/wayrdp.conf"
	echo ">> Installed default config to ~/.config/wayrdp/wayrdp.conf"
fi

# 3. Offer to set the NLA password (writes the SAM file → enables NLA; the default
#    config has the 'ntlm-sam' key on). Without it, auth is TLS + PAM.
if [ -t 0 ]; then
	printf ">> Set an NLA password now (enables Network Level Authentication)? [y/N] "
	read -r reply || reply=n
	case "$reply" in
	[Yy]*)
		wayrdp --set-nla-password || echo "   (set it later with: wayrdp --set-nla-password)"
		;;
	*)
		echo "   skipped — auth stays TLS + PAM; set later with: wayrdp --set-nla-password"
		;;
	esac
fi

# 4. Offer to enable + start the user service (only when interactive).
systemctl --user daemon-reload 2>/dev/null || true
if [ -t 0 ]; then
	printf ">> Enable wayrdp to start on login, and start it now? [y/N] "
	read -r reply || reply=n
	case "$reply" in
	[Yy]*)
		if systemctl --user enable --now wayrdp; then
			echo "   enabled + started."
		else
			echo "   enable/start failed — retry after reboot: systemctl --user enable --now wayrdp"
		fi
		;;
	*)
		echo "   skipped — enable later with: systemctl --user enable --now wayrdp"
		;;
	esac
fi

echo
if [ "$NEED_REBOOT" -eq 1 ]; then
	echo "!! REBOOT now — a new 'input' group only reaches your graphical session"
	echo "   after a full reboot (a GUI log out/in does NOT refresh it; don't use"
	echo "   sg/newgrp, which break the desktop portal's screen-cast)."
fi
echo "After that, the first connection prompts once for screen-share consent; silent after."
