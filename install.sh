#!/bin/sh
# wayrdp installer. Builds a release binary (no sanitizers, no diagnostic modes)
# and installs the binary, PAM service, the uinput udev rule + module autoload,
# the 'input' group membership, a systemd *user* service and a default config.
# System files use sudo; user files go in $HOME.
#
#   PREFIX=/usr/local ./install.sh        # default
#   PREFIX=$HOME/.local ./install.sh      # rootless-ish (still needs sudo for PAM/udev)
set -eu

PREFIX="${PREFIX:-/usr/local}"
SUDO="${SUDO:-sudo}"
SRC_DIR=$(cd "$(dirname "$0")" && pwd)
cd "$SRC_DIR"

echo ">> Building wayrdp (release: NVENC, no diagnostic modes)..."
./build.sh release

echo ">> Installing binary to $PREFIX/bin (sudo)..."
$SUDO install -Dm755 build/release/wayrdp "$PREFIX/bin/wayrdp"

echo ">> Installing PAM service /etc/pam.d/wayrdp (sudo)..."
$SUDO install -Dm644 packaging/pam.d/wayrdp /etc/pam.d/wayrdp

# --- Input injection via /dev/uinput ---------------------------------------
# wayrdp injects keyboard/pointer events through /dev/uinput, which is root-only
# by default. We grant the 'input' group access via a udev rule, but that rule
# only fires once the uinput *module* is loaded — so we also autoload the module
# and load it now (which makes udev apply the rule to the existing static node).

echo ">> Ensuring the 'input' group exists (sudo)..."
getent group input >/dev/null 2>&1 || $SUDO groupadd input

echo ">> Installing udev rule for /dev/uinput (sudo)..."
$SUDO install -Dm644 packaging/udev/99-wayrdp-uinput.rules \
	/etc/udev/rules.d/99-wayrdp-uinput.rules

echo ">> Autoloading the uinput module at boot (sudo)..."
$SUDO install -Dm644 packaging/modules-load.d/wayrdp-uinput.conf \
	/etc/modules-load.d/wayrdp-uinput.conf

echo ">> Applying the rule and loading uinput now (sudo)..."
$SUDO udevadm control --reload-rules || true
$SUDO modprobe uinput || true                       # load now -> fires the udev rule
$SUDO udevadm trigger --subsystem-match=misc --action=add || true  # re-apply if already loaded

echo ">> Adding '$USER' to the 'input' group (sudo)..."
if id -nG "$USER" 2>/dev/null | tr ' ' '\n' | grep -qx input; then
	echo "   ('$USER' is already a member)"
else
	$SUDO usermod -aG input "$USER"
fi

# Show the resulting permissions so the user can confirm the rule took effect.
if [ -e /dev/uinput ]; then
	echo "   /dev/uinput is now: $(ls -l /dev/uinput)"
fi

echo ">> Installing systemd user service..."
mkdir -p "$HOME/.config/systemd/user"
sed "s|^ExecStart=.*|ExecStart=$PREFIX/bin/wayrdp|" packaging/systemd/wayrdp.service \
	> "$HOME/.config/systemd/user/wayrdp.service"
systemctl --user daemon-reload 2>/dev/null || true

echo ">> Installing default config (if absent)..."
mkdir -p "$HOME/.config/wayrdp"
if [ ! -f "$HOME/.config/wayrdp/wayrdp.conf" ]; then
	cp packaging/wayrdp.conf.example "$HOME/.config/wayrdp/wayrdp.conf"
fi

# Offer to set the NLA password now (writes the SAM file → enables Network Level
# Authentication; the default config has the 'ntlm-sam' key on). Without it, auth
# is TLS + PAM. Interactive only; --set-nla-password prompts for the password.
if [ -t 0 ]; then
	printf ">> Set an NLA password now (enables Network Level Authentication)? [y/N] "
	read -r reply || reply=n
	case "$reply" in
	[Yy]*)
		"$PREFIX/bin/wayrdp" --set-nla-password ||
			echo "   (set it later with: wayrdp --set-nla-password)"
		;;
	*)
		echo "   skipped — auth stays TLS + PAM; set later with: wayrdp --set-nla-password"
		;;
	esac
fi

# Offer to enable + start the service. Only prompt on an interactive terminal;
# a piped/non-interactive run leaves it disabled (the safe default).
SERVICE_NOTE="Not enabled — enable later with: systemctl --user enable --now wayrdp"
if [ -t 0 ]; then
	printf ">> Enable wayrdp to start on login, and start it now? [y/N] "
	read -r reply || reply=n
	case "$reply" in
	[Yy]*)
		if systemctl --user enable --now wayrdp; then
			SERVICE_NOTE="Enabled + started (input injection works after the reboot below)."
		else
			SERVICE_NOTE="enable/start failed — retry after reboot: systemctl --user enable --now wayrdp"
		fi
		;;
	esac
fi

cat <<EOF

wayrdp installed.
  Service: $SERVICE_NOTE

Next steps:
  1. REBOOT (recommended). A new 'input' group only reaches processes spawned by
     your graphical session after a full reboot — a GUI log out/in usually does
     NOT refresh it, so /dev/uinput access (input injection) only works once you
     reboot. (Do not work around this with 'sg'/'newgrp' to launch the server:
     those make the process non-dumpable and the desktop portal then refuses the
     screen-cast.)
  2. After rebooting, verify: id | grep input   and   ls -l /dev/uinput
     (expect 'crw-rw---- root input'). If you enabled the service, it auto-starts.
  3. Edit ~/.config/wayrdp/wayrdp.conf as needed.
  4. First run pops a one-time screen-share consent dialog; after that it is silent.
EOF
