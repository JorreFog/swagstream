#!/bin/bash
# One-time root setup for swagstream (run with: sudo bash tools/root/setup-root.sh USER).
# 1) nvidia_drm vblank events (needs reboot)  2) narrow sudo rule for the KMS capture helper.
# Undo: rm /etc/modprobe.d/swagstream-nvidia-vblank.conf /etc/sudoers.d/swagstream /usr/local/sbin/swagstream-root
#       rm -r /usr/local/libexec/swagstream; mkinitcpio -P; reboot
set -euo pipefail
user=${1:?user name}
here=$(cd "$(dirname "$0")" && pwd)
echo 'options nvidia_drm vblank=1' > /etc/modprobe.d/swagstream-nvidia-vblank.conf
sed "s/@GROUP@/$(id -gn "$user")/" "$here/swagstream-root" > /usr/local/sbin/swagstream-root
chown root:root /usr/local/sbin/swagstream-root; chmod 0755 /usr/local/sbin/swagstream-root
rule="$user ALL=(root) NOPASSWD: /usr/local/sbin/swagstream-root"
echo "$rule" > /etc/sudoers.d/swagstream.tmp
visudo -cf /etc/sudoers.d/swagstream.tmp && chmod 0440 /etc/sudoers.d/swagstream.tmp && mv /etc/sudoers.d/swagstream.tmp /etc/sudoers.d/swagstream
if [[ -x /usr/bin/limine-mkinitcpio ]]; then /usr/bin/limine-mkinitcpio </dev/null; else /usr/bin/mkinitcpio -P </dev/null; fi
echo "DONE: vblank conf + initramfs rebuilt (active after reboot); sudo rule:"; sudo -l -U "$user" | grep swagstream-root
