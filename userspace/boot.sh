#!/bin/bash
# Persistent boot script for cannon Linux (rootfs on UFS userdata).
# PID 1 enters here via switch_root from the initramfs.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root

mkdir -p /dev /proc /sys /run /tmp /dev/pts /dev/shm \
         /sys/fs/cgroup /sys/fs/pstore /var/log
mountpoint -q /dev || mount -t devtmpfs devtmpfs /dev 2>/dev/null
mkdir -p /dev/pts /dev/shm /dev/binderfs
mountpoint -q /proc || mount -t proc proc /proc 2>/dev/null
mountpoint -q /sys || mount -t sysfs sys /sys 2>/dev/null
mountpoint -q /dev/pts || mount -t devpts devpts /dev/pts 2>/dev/null
mountpoint -q /tmp || mount -t tmpfs -o mode=1777 tmpfs /tmp 2>/dev/null
mountpoint -q /dev/shm || mount -t tmpfs -o mode=1777 tmpfs /dev/shm 2>/dev/null
mountpoint -q /run || mount -t tmpfs -o mode=1777 tmpfs /run 2>/dev/null
mountpoint -q /sys/fs/cgroup || mount -t cgroup2 none /sys/fs/cgroup 2>/dev/null
mountpoint -q /dev/binderfs || mount -t binder binder /dev/binderfs 2>/dev/null
mountpoint -q /sys/fs/pstore || mount -t pstore pstore /sys/fs/pstore 2>/dev/null
mkdir -p /run/dbus /run/user/0 /run/user/0/denial /run/user/0/pulse /run/udev \
         /tmp/.X11-unix /tmp/.ICE-unix
chmod 700 /run/user/0 /run/user/0/denial
chmod 755 /run/user/0/pulse
chmod 1777 /tmp/.X11-unix /tmp/.ICE-unix

# Enable 2 GiB ZRAM swap for comfortable Denial + Waydroid headroom
if [ -b /dev/zram0 ] && [ -w /sys/block/zram0/disksize ]; then
    echo 2G > /sys/block/zram0/disksize 2>/dev/null && \
    mkswap /dev/zram0 >/dev/null 2>&1 && \
    swapon -p 100 /dev/zram0 2>/dev/null || true
fi

# Ensure a sane clock when RTC starts at epoch
if [ "$(date +%Y)" -lt 2026 ]; then
    date -s "2026-12-24 11:30:00" >/dev/null 2>&1 || true
fi

# Cold-boot touchscreen bind (downloads FT8720M firmware from /lib/firmware if PRAM was empty).
# The touch controller sits on spi@11018000; match by physical address because the
# spiN.0 bus number shifts when other SPI masters (e.g. spi@11012000 IMU) are enabled.
for _d in /sys/bus/spi/devices/spi*.0; do
    case "$(readlink -f "$_d")" in
        *11018000.spi*)
            _dev=$(basename "$_d")
            [ -e "/sys/bus/spi/drivers/fts_ts/$_dev" ] || echo "$_dev" > /sys/bus/spi/drivers/fts_ts/bind 2>/dev/null || true
            ;;
    esac
done
unset _d _dev

# Bosch BMI220 accelerometer/gyroscope on spi@11012000 (auto-rotate data source)
[ -f /root/bmi270_core.ko ] && insmod /root/bmi270_core.ko 2>/dev/null || true
[ -f /root/bmi270_spi.ko ] && insmod /root/bmi270_spi.ko 2>/dev/null || true

# Start udev early so PipeWire/WirePlumber, UPower, and Denial see all devices
export SYSTEMD_IGNORE_CHROOT=1
/usr/lib/systemd/systemd-udevd --daemon
sleep 1
/usr/bin/udevadm trigger --action=add --subsystem-match=input --subsystem-match=power_supply --subsystem-match=backlight --subsystem-match=leds
/usr/bin/udevadm settle --timeout=3

# Start system + session D-Bus (used by Waydroid, Denial, PipeWire, BlueZ, iwd, UPower)
rm -f /run/dbus/pid /run/dbus/system_bus_socket /run/user/0/bus
dbus-uuidgen --ensure=/etc/machine-id 2>/dev/null || true
dbus-uuidgen --ensure=/var/lib/dbus/machine-id 2>/dev/null || true
dbus-daemon --system --fork 2>/dev/null || true
dbus-daemon --session --address=unix:path=/run/user/0/bus --fork 2>/dev/null || true

export XDG_RUNTIME_DIR=/run/user/0
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus
export GTK_IM_MODULE=wayland
export QT_IM_MODULE=wayland
export XMODIFIERS=@im=fcitx

# Minimal org.freedesktop.login1 shim so Denial UI Reboot & PowerOff work without systemd
if [ -x /usr/local/bin/minilogind ]; then
    /usr/local/bin/minilogind > /var/log/minilogind.log 2>&1 &
    # Wait briefly for org.freedesktop.login1 to acquire its D-Bus name so UPower connects cleanly
    for _ in $(seq 1 20); do
        python3 -c "import dbus; b=dbus.SystemBus(); raise SystemExit(0 if 'org.freedesktop.login1' in b.list_names() else 1)" 2>/dev/null && break
        sleep 0.2
    done
fi

# Start UPower so Denial status bar & Settings display real battery % and charging state
if [ -x /usr/lib/upowerd ]; then
    /usr/lib/upowerd > /var/log/upowerd.log 2>&1 &
fi

# Start PipeWire audio stack BEFORE Waydroid so /run/user/0/pulse/native is a real socket
# (Android video/media playback stalls if audio_hw_primary cannot open PulseAudio pcm_out)
rm -f /run/user/0/pulse/native /run/user/0/pulse/pid
if [ -x /usr/bin/pipewire ] && [ -x /usr/bin/pipewire-pulse ]; then
    /usr/bin/pipewire > /var/log/pipewire.log 2>&1 &
    if [ -x /usr/bin/wireplumber ]; then
        /usr/bin/wireplumber > /var/log/wireplumber.log 2>&1 &
    fi
    /usr/bin/pipewire-pulse > /var/log/pipewire-pulse.log 2>&1 &
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        [ -S /run/user/0/pulse/native ] && break
        sleep 0.2
    done
    [ -S /run/user/0/pulse/native ] && chmod 777 /run/user/0/pulse/native 2>/dev/null || true
fi
[ -e /run/user/0/pulse/native ] || touch /run/user/0/pulse/native

# Apply persistent network sysctl (fq + bbr + socket buffers) BEFORE bringing up wlan0
if [ -f /etc/sysctl.d/99-cannon-net.conf ]; then
    sysctl -p /etc/sysctl.d/99-cannon-net.conf >/dev/null 2>&1 || true
fi

# Bootstrap MT6853 CONNSYS + Wi-Fi/BT firmware, bind driver, and start iwd + bluetoothd
if [ -x /usr/local/bin/cannon-wifi-init ]; then
    /usr/local/bin/cannon-wifi-init > /var/log/cannon-wifi.log 2>&1 &
fi

# Apply persistent USB gadget mode (composite RNDIS+ACM or single g_serial)
if [ -x /usr/local/bin/cannon-usb-gadget ]; then
    /usr/local/bin/cannon-usb-gadget boot >> /var/log/cannon-usb.log 2>&1 &
fi

# Start OpenSSH server for convenient Wi-Fi SSH access (controlled by `tools ssh enable/disable`)
if [ -x /usr/bin/sshd ] && [ "$(cat /etc/cannon-ssh-autostart 2>/dev/null || echo on)" != "off" ]; then
    mkdir -p /run/sshd
    [ -f /etc/ssh/ssh_host_ed25519_key ] || ssh-keygen -A >/dev/null 2>&1 || true
    /usr/bin/sshd >/var/log/sshd.log 2>&1 || true
fi

/usr/bin/seatd -g root >/run/seatd.log 2>&1 &
sleep 1

# Sync LM36273 backlight with DRM DSI-1 DPMS state:
# Kernel backlight driver (CONFIG_BACKLIGHT_LM36273) handles native DPMS + brightness when present.
# Only fall back to userspace dpms-backlight if kernel class never appears (wait up to 5s to avoid race).
if [ -x /usr/local/bin/dpms-backlight ]; then
    for _ in $(seq 1 25); do
        [ -d /sys/class/backlight/lm36273 ] && break
        sleep 0.2
    done
    if [ ! -d /sys/class/backlight/lm36273 ]; then
        /usr/local/bin/dpms-backlight daemon > /var/log/dpms-backlight.log 2>&1 &
    fi
fi

export DENIAL_NO_VULKAN=1
export DENIAL_SHELL_PROFILE=mobile
export DENIAL_DISPLAY_WAIT=15
export LIBGL_ALWAYS_SOFTWARE=0
export DENIAL_RUST_LOG=denial=debug,smithay=info
/usr/bin/denial-session > /var/log/denial.log 2>&1 &
echo "BOOT: denial-session started pid=$!" > /dev/kmsg

# Start fcitx5 (English + Chinese Pinyin) once Denial's Wayland socket is ready
if [ -x /usr/bin/fcitx5 ]; then
    (
        for _ in $(seq 1 50); do
            [ -S /run/user/0/wayland-1 ] && break
            sleep 0.3
        done
        if [ -S /run/user/0/wayland-1 ]; then
            WAYLAND_DISPLAY=wayland-1 exec /usr/bin/fcitx5 > /var/log/fcitx5.log 2>&1
        fi
    ) &
fi

# Mount MicroSD card (/dev/mmcblk0p1 -> /tf) if present
if [ -b /dev/mmcblk0p1 ]; then
    mkdir -p /tf
    mountpoint -q /tf || mount -t exfat -o noatime /dev/mmcblk0p1 /tf >/dev/null 2>&1 || true
fi

# Initialize hardware audio routing + PipeWire sink
[ -x /usr/local/bin/cannon-audio-init ] && /usr/local/bin/cannon-audio-init &
# Power down the MT6359 DAC/HP/lineout and AW87519 speaker PA while the
# PipeWire sink volume is 0 (kills the audible analog noise floor during
# muted playback; agent.md 10.114). Restarts automatically via systemctl shim.
mkdir -p /var/log/shimctl
if [ -x /usr/local/bin/cannon-audio-mute ]; then
    /usr/local/bin/systemctl start cannon-audio-mute.service >/var/log/shimctl/cannon-audio-mute-boot.log 2>&1
fi

# Auto-start Wi-Fi hotspot if persistent autostart=on or one-shot flag set
[ -x /usr/local/bin/tools ] && /usr/local/bin/tools hotspot boot >> /var/log/cannon-hotspot-boot.log 2>&1 &

# keep PID 1 alive and provide a serial shell on the USB gadget
while true; do
    if [ -c /dev/ttyGS0 ]; then
        setsid sh -c 'exec sh -i < /dev/ttyGS0 > /dev/ttyGS0 2>&1'
        echo "BOOT: shell exited, restarting" > /dev/kmsg
        sleep 1
    else
        sleep 2
    fi
done
