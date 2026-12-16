#!/bin/bash
# Runs as root in a container of the installed packages (install.sh): everything that makes it
# the image's root file system. Takes well under a minute, and runs on every build.
#   configure.sh USER HOSTNAME THEME
set -euo pipefail
user=$1 hostname=$2 theme=$3
export LC_ALL=C OMARCHY_PATH=/usr/share/omarchy PATH=/usr/share/omarchy/bin:/usr/local/sbin:/usr/local/bin:/usr/bin
note() { echo "==> $*"; }

note "this image's own files"
cp -rT --no-preserve=ownership,timestamps /build/files /
chmod 755 /usr/local/sbin/kw-init /usr/lib/omarchy-vm/*

note "locale, time zone, accounts"
echo 'en_US.UTF-8 UTF-8' > /etc/locale.gen
locale-gen > /dev/null
echo 'LANG=en_US.UTF-8' > /etc/locale.conf
ln -sfn /usr/share/zoneinfo/UTC /etc/localtime
userdel -rf alarm 2> /dev/null || true
id "$user" > /dev/null 2>&1 || useradd --create-home --shell /bin/bash --groups wheel,input,video,audio,render "$user"
echo "$user:$user" | chpasswd
passwd --delete root > /dev/null
echo '%wheel ALL=(ALL:ALL) ALL' > /etc/sudoers.d/10-omarchy-vm
chmod 440 /etc/sudoers.d/10-omarchy-vm

note "Omarchy's user setup"
install -d -m 755 /var/lib/omarchy/image
printf 'format=1\nplatform=aarch64\n' > /var/lib/omarchy/image/target
as_user() { runuser -u "$user" -- env -C "/home/$user" HOME="/home/$user" USER="$user" LOGNAME="$user" LANG=en_US.UTF-8 LC_ALL= \
    OMARCHY_PATH=/usr/share/omarchy PATH="$PATH" OMARCHY_SETUP_CONTEXT=iso-chroot "$@"; }
state=/home/$user/.local/state/omarchy
# shellcheck disable=SC2016 # the user's shell expands these
as_user dbus-run-session -- bash -euc '
    omarchy-provision-user --force --first-install
    for step in gnome-theme gtk-primary-paste gtk-window-buttons; do
        bash "$OMARCHY_PATH/install/user/first-run/$step.sh"
    done
    OMARCHY_THEME_HEADLESS=1 omarchy-theme-set "$1"' _ "$theme"
[[ $(< "$state/current/theme.name") == "$theme" ]] || { echo "configure: the theme is not $theme" >&2; exit 1; }

note "a machine without a GPU, on a screen of its own"
# What Omarchy does in a virtual machine (install/user/hardware/vm-no-animations.sh): no
# animations, blur or shadows, opaque windows. No idle lock or screensaver either, no intro
# videos, and no first-login tour, which asks for packages and Wi-Fi.
# shellcheck disable=SC2016
as_user bash -euc '
    state=$HOME/.local/state/omarchy
    mkdir -p "$state/toggles/hypr" "$state/indicators" "$state/done"
    cp "$OMARCHY_PATH"/default/hypr/toggles/{no-animations,window-opaque}.lua "$state/toggles/hypr/"
    touch "$state/toggles/background-intros-off" "$state/indicators/stay-awake" "$state/software-rendering-noticed"
    touch "$state/done/first-run-user"
    # The session is OMARCHY_SESSION_ID=vm (environment.d) and marked as started: no startup cover, which
    # is a second Quickshell at the busiest moment.
    echo vm > "$state/background-intro.session-id"'
cat >> "/home/$user/.config/hypr/monitors.lua" <<'LUA'

-- The image's display is a window of the host: one to one, whatever its size.
hl.monitor({ output = "", mode = "preferred", position = "auto", scale = 1 })
hl.env("GDK_SCALE", "1")
LUA
# The bar and the dock without what this image leaves out: pins of applications that are not
# installed, and widgets that poll for hardware it lacks or for web services (the one for coding
# agents keeps two CPUs busy for seconds after each login).
shell=/home/$user/.config/omarchy/shell.json
jq '.dock.pinned = ["omarchy-terminal", "nvim", "btop"]
    | .bar.layout |= map_values(map(select(.id | IN("omarchy.agents", "omarchy.bluetooth", "omarchy.camera",
        "omarchy.mv7plus", "omarchy.weather", "omarchy.system-update", "omarchy.power") | not)))' \
    "$OMARCHY_PATH/config/omarchy/shell.json" > /tmp/shell.json
install -D -o "$user" -g "$user" -m 644 /tmp/shell.json "$shell"
# Daemons of the first-run step that this machine has no use for stay off; the shell needs none.
rm -f /usr/lib/environment.d/10-omarchy-fcitx.conf
for unit in omarchy-browser-prewarm.service gcr-ssh-agent.socket ssh-agent.socket keyboxd.socket dirmngr.socket \
    gpg-agent.socket gpg-agent-ssh.socket gpg-agent-extra.socket gpg-agent-browser.socket systemd-importd.socket \
    systemd-machined.socket systemd-storage-fs.socket systemd-ask-password.socket systemd-tmpfiles-clean.timer; do
    ln -sfn /dev/null "/etc/systemd/user/$unit"
done

note "services"
systemctl disable sshd.service greetd.service getty@tty1.service > /dev/null 2>&1 || true
systemctl enable kw-net.service kw-serve.service omarchy-console.service omarchy-desktop.service 2> /dev/null
# Not for this machine: no virtual terminals, modules, TPM, disks to check, boot splash or
# clock to set; the host's kernel layer does the network. serial-getty@hvc0 would wait for a
# udev device that never comes.
mask=(
    serial-getty@hvc0.service getty.target console-getty.service
    systemd-networkd.service systemd-networkd.socket systemd-networkd-varlink.socket
    systemd-networkd-varlink-metrics.socket systemd-networkd-resolve-hook.socket
    systemd-networkd-wait-online.service systemd-network-generator.service systemd-resolved.service
    systemd-resolved-monitor.socket systemd-resolved-varlink.socket systemd-timesyncd.service
    NetworkManager.service NetworkManager-wait-online.service network-online.target
    systemd-firstboot.service systemd-homed.service systemd-oomd.service systemd-oomd.socket
    systemd-userdbd.socket systemd-userdbd.service
    systemd-modules-load.service kmod-static-nodes.service systemd-binfmt.service
    proc-sys-fs-binfmt_misc.automount proc-sys-fs-binfmt_misc.mount
    dev-hugepages.mount sys-kernel-debug.mount sys-kernel-tracing.mount sys-kernel-config.mount
    ldconfig.service systemd-hwdb-update.service systemd-journal-catalog-update.service
    systemd-update-done.service systemd-update-utmp.service systemd-sysusers.service
    systemd-boot-random-seed.service systemd-random-seed.service systemd-repart.service
    systemd-hibernate-clear.service systemd-machine-id-commit.service systemd-journal-flush.service
    systemd-pcrmachine.service systemd-pcrnvdone.service systemd-pcrosseparator.service
    systemd-pcrphase-sysinit.service systemd-pcrphase.service systemd-pcrproduct.service
    systemd-tpm2-setup-early.service systemd-tpm2-setup.service systemd-pcrextend.socket
    systemd-pcrlock.socket systemd-bootctl.socket systemd-creds.socket systemd-cryptenroll.socket
    systemd-factory-reset.socket systemd-importd.socket systemd-machined.socket
    systemd-repart.socket systemd-storage-block.socket systemd-storage-fs.socket
    systemd-sysext.socket systemd-sysinstall.socket systemd-sysupdate.socket systemd-mute-console.socket
    systemd-ask-password-console.path systemd-ask-password-wall.path systemd-ask-password.socket
    systemd-journald-audit.socket dm-event.socket
    plymouth-start.service plymouth-read-write.service plymouth-quit.service plymouth-quit-wait.service
    plymouth-halt.service plymouth-poweroff.service plymouth-reboot.service plymouth-kexec.service
    omarchy-shutdown-ramfs.timer omarchy-shutdown-splash.service omarchy-splash-hold.service ufw.service
    archlinux-keyring-wkd-sync.timer shadow.timer systemd-tmpfiles-clean.timer
    {dirmngr,gpg-agent,gpg-agent-browser,gpg-agent-extra,gpg-agent-ssh,keyboxd}@etc-pacman.d-gnupg.socket
)
for unit in "${mask[@]}"; do ln -sfn /dev/null "/etc/systemd/system/$unit"; done
install -d /etc/systemd/journald.conf.d /etc/systemd/system.conf.d /etc/systemd/logind.conf.d /etc/systemd/coredump.conf.d
printf '[Journal]\nStorage=volatile\nRuntimeMaxUse=32M\nAudit=no\nForwardToConsole=no\n' > /etc/systemd/journald.conf.d/90-omarchy-vm.conf
printf '[Manager]\nShowStatus=no\nLogLevel=notice\nLogTarget=journal-or-kmsg\nDefaultTimeoutStartSec=180s\n' > /etc/systemd/system.conf.d/90-omarchy-vm.conf
install -d /etc/systemd/user.conf.d
printf '[Manager]\nDefaultTimeoutStartSec=180s\n' > /etc/systemd/user.conf.d/90-omarchy-vm.conf
printf '[Login]\nNAutoVTs=0\nReserveVT=0\nHandlePowerKey=ignore\nIdleAction=ignore\nKillUserProcesses=no\n' > /etc/systemd/logind.conf.d/90-omarchy-vm.conf
printf '[Coredump]\nStorage=none\nProcessSizeMax=0\n' > /etc/systemd/coredump.conf.d/90-omarchy-vm.conf

note "pacman for the running system"
omarchy-apply-pacman stable > /dev/null
grep -q '^SigLevel *= *Required' /etc/pacman.conf
# The keys it trusts stay; the private key that signed them does not go into an image.
gpgconf --homedir /etc/pacman.d/gnupg --kill all 2> /dev/null || true
rm -rf /etc/pacman.d/gnupg/private-keys-v1.d /etc/pacman.d/gnupg/openpgp-revocs.d
find /etc/pacman.d/gnupg -name 'S.*' -delete

note "what the base image looks for"
echo omarchy > /usr/lib/kw-distro
echo "$hostname" > /usr/lib/omarchy-vm/hostname
pacman -Q 2> /dev/null > /usr/lib/omarchy-vm/packages

note "trimming"
rm -rf /usr/share/{man,doc,info,gtk-doc,help} /usr/include /usr/lib/modules /usr/lib/firmware /var/cache/pacman/pkg/*
find /boot -mindepth 1 -delete
find /usr/share/locale -mindepth 1 -maxdepth 1 -type d ! -name 'en*' -exec rm -rf {} +
find /usr/share/omarchy/themes -type d -name intros -exec rm -rf {} + 2> /dev/null || true
find /usr/share/i18n/locales -type f ! -name 'en_US' ! -name 'C' ! -name 'POSIX' ! -name 'i18n*' ! -name 'iso*' ! -name 'translit*' -delete
find /usr/lib -name '*.a' -delete
rm -rf /usr/share/qt6/translations /usr/share/icons/HighContrast /usr/share/iso-codes /usr/lib/cmake /usr/lib/pkgconfig
rm -rf /tmp/* /var/tmp/* /root/.gnupg /etc/ssh/ssh_host_* /etc/*- /home/"$user"/.cache/* /var/lib/systemd/*
find /var/log -mindepth 1 ! -name pacman.log -delete # fastfetch tells the system's age by it
rm -f /etc/profile.d/80-systemd-osc-context.sh /usr/lib/tmpfiles.d/20-systemd-osc-context.conf
mkdir -p /data /run /proc /sys /dev /tmp /mnt
chmod 1777 /tmp
chown -R "$user:$user" "/home/$user"
if [[ -s /warm.tar ]]; then
    note "the warm caches of a first session"
    runuser -u "$user" -- tar -x --no-same-owner -C "/home/$user/.cache" -f - < /warm.tar
fi
systemd-analyze verify --man=no /etc/systemd/system/{omarchy-console,omarchy-desktop,omarchy-desktop-ready,kw-net,kw-serve}.service 2>&1 |
    grep -F /etc/systemd/system/ | grep -v 'kwbox\|/usr/lib/kw/' || true
