#!/bin/bash
# Manage USB gadget mode on cannon (11201000.usb):
#   serial    - single g_serial CDC-ACM (COM port / ttyGS0)
#   composite - configfs RNDIS USB Ethernet + CDC-ACM serial (192.168.7.1/24 + NAT)
#   status    - show active USB gadget mode and interface state
#   boot      - apply persistent mode from /etc/cannon-usb-mode (default: serial)
set -euo pipefail
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

UDC="11201000.usb"
GDIR="/sys/kernel/config/usb_gadget/g1"
MODE_FILE="/etc/cannon-usb-mode"
SHARE_FILE="/etc/cannon-usb-share"
USB_IF="usb0"
USB_IP="192.168.7.1"
USB_NET="192.168.7.0/24"
DNSMASQ_PID="/run/cannon-usb-dnsmasq.pid"

ensure_configfs() {
    mkdir -p /sys/kernel/config
    mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config
}

stop_usb_net() {
    if [ -f "$DNSMASQ_PID" ]; then
        kill "$(cat "$DNSMASQ_PID" 2>/dev/null)" 2>/dev/null || true
        rm -f "$DNSMASQ_PID"
    fi
    while iptables -t nat -D POSTROUTING -s "$USB_NET" -o wlan0 -j MASQUERADE 2>/dev/null; do :; done
    while iptables -D FORWARD -i "$USB_IF" -o wlan0 -j ACCEPT 2>/dev/null; do :; done
    while iptables -D FORWARD -i wlan0 -o "$USB_IF" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT 2>/dev/null; do :; done
}

start_usb_net() {
    local share
    share="$(cat "$SHARE_FILE" 2>/dev/null || echo off)"
    for _ in $(seq 1 25); do
        [ -d "/sys/class/net/$USB_IF" ] && break
        sleep 0.1
    done
    [ -d "/sys/class/net/$USB_IF" ] || return 0
    ip addr flush dev "$USB_IF" 2>/dev/null || true
    ip addr add "${USB_IP}/24" dev "$USB_IF" 2>/dev/null || true
    ip link set "$USB_IF" up 2>/dev/null || true
    if command -v tc >/dev/null 2>&1; then
        tc qdisc replace dev "$USB_IF" root fq 2>/dev/null || true
    fi
    if [ -f "$DNSMASQ_PID" ]; then
        kill "$(cat "$DNSMASQ_PID" 2>/dev/null)" 2>/dev/null || true
        rm -f "$DNSMASQ_PID"
    fi
    if command -v dnsmasq >/dev/null 2>&1; then
        local dns_opts="--dhcp-option=option:dns-server,${USB_IP}"
        if [ "$share" = "on" ]; then
            echo 1 > /proc/sys/net/ipv4/ip_forward 2>/dev/null || true
            iptables -t nat -C POSTROUTING -s "$USB_NET" -o wlan0 -j MASQUERADE 2>/dev/null || \
                iptables -t nat -A POSTROUTING -s "$USB_NET" -o wlan0 -j MASQUERADE 2>/dev/null || true
            iptables -C FORWARD -i "$USB_IF" -o wlan0 -j ACCEPT 2>/dev/null || \
                iptables -A FORWARD -i "$USB_IF" -o wlan0 -j ACCEPT 2>/dev/null || true
            iptables -C FORWARD -i wlan0 -o "$USB_IF" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || \
                iptables -A FORWARD -i wlan0 -o "$USB_IF" -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || true
            dns_opts="--dhcp-option=option:router,${USB_IP} --dhcp-option=option:dns-server,${USB_IP}"
        else
            dns_opts="--dhcp-option=option:router --dhcp-option=option:dns-server"
        fi
        # shellcheck disable=SC2086
        dnsmasq \
            --interface="$USB_IF" \
            --bind-interfaces \
            --listen-address="$USB_IP" \
            --dhcp-range=192.168.7.10,192.168.7.20,255.255.255.0,1h \
            --cache-size=1024 \
            --min-cache-ttl=300 \
            --neg-ttl=60 \
            --pid-file="$DNSMASQ_PID" \
            --dhcp-leasefile=/run/cannon-usb-dnsmasq.leases \
            $dns_opts \
            2>/dev/null || true
    fi
}

unbind_all() {
    ensure_configfs
    if [ -f "$GDIR/UDC" ] && [ -n "$(cat "$GDIR/UDC" 2>/dev/null)" ]; then
        echo "" > "$GDIR/UDC" 2>/dev/null || true
        sleep 0.2
    fi
    if [ -e /sys/bus/gadget/drivers/g_serial/gadget.0 ]; then
        echo gadget.0 > /sys/bus/gadget/drivers/g_serial/unbind 2>/dev/null || true
        sleep 0.3
    fi
}

teardown_g1() {
    if [ -d "$GDIR" ]; then
        [ -n "$(cat "$GDIR/UDC" 2>/dev/null)" ] && echo "" > "$GDIR/UDC" 2>/dev/null || true
        rm -f "$GDIR/os_desc/c.1" "$GDIR/configs/c.1/rndis.usb0" "$GDIR/configs/c.1/acm.GS0" 2>/dev/null || true
        rmdir "$GDIR/configs/c.1/strings/0x409" "$GDIR/configs/c.1" 2>/dev/null || true
        rmdir "$GDIR/functions/rndis.usb0" "$GDIR/functions/acm.GS0" 2>/dev/null || true
        rmdir "$GDIR/strings/0x409" "$GDIR" 2>/dev/null || true
    fi
}

apply_serial() {
    stop_usb_net
    ensure_configfs
    teardown_g1
    sleep 0.2
    if [ ! -e /sys/bus/gadget/drivers/g_serial/gadget.0 ] && [ -e /sys/bus/gadget/drivers/g_serial/bind ]; then
        echo gadget.0 > /sys/bus/gadget/drivers/g_serial/bind 2>/dev/null || true
    fi
    echo "serial" > "$MODE_FILE"
    echo "USB gadget switched to: serial (g_serial / ttyGS0)"
}

apply_composite() {
    ensure_configfs
    unbind_all
    teardown_g1

    mkdir -p "$GDIR/strings/0x409" "$GDIR/configs/c.1/strings/0x409"
    echo 0x1d6b > "$GDIR/idVendor"
    echo 0x0104 > "$GDIR/idProduct"
    echo 0x0100 > "$GDIR/bcdDevice"
    echo 0x0200 > "$GDIR/bcdUSB"
    echo 0xEF > "$GDIR/bDeviceClass"
    echo 0x02 > "$GDIR/bDeviceSubClass"
    echo 0x01 > "$GDIR/bDeviceProtocol"

    echo "cannon-usb-0001" > "$GDIR/strings/0x409/serialnumber"
    echo "Cannon Linux" > "$GDIR/strings/0x409/manufacturer"
    echo "Cannon USB RNDIS+ACM" > "$GDIR/strings/0x409/product"
    echo "RNDIS + Serial" > "$GDIR/configs/c.1/strings/0x409/configuration"
    echo 500 > "$GDIR/configs/c.1/MaxPower"
    echo 0x80 > "$GDIR/configs/c.1/bmAttributes"

    # Windows 10/11 auto-binds RNDIS driver via Microsoft OS Descriptors
    echo 1 > "$GDIR/os_desc/use"
    echo 0xcd > "$GDIR/os_desc/b_vendor_code"
    echo "MSFT100" > "$GDIR/os_desc/qw_sign"

    mkdir -p "$GDIR/functions/rndis.usb0"
    echo "02:ca:11:00:00:01" > "$GDIR/functions/rndis.usb0/dev_addr"
    echo "02:ca:11:00:00:02" > "$GDIR/functions/rndis.usb0/host_addr"
    echo "RNDIS" > "$GDIR/functions/rndis.usb0/os_desc/interface.rndis/compatible_id"
    echo "5162001" > "$GDIR/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id"

    mkdir -p "$GDIR/functions/acm.GS0"

    # Order matters on Windows: RNDIS must precede ACM
    ln -s "$GDIR/functions/rndis.usb0" "$GDIR/configs/c.1/"
    ln -s "$GDIR/functions/acm.GS0" "$GDIR/configs/c.1/"
    ln -s "$GDIR/configs/c.1" "$GDIR/os_desc/"

    if ! echo "$UDC" > "$GDIR/UDC"; then
        echo "Failed to bind $UDC to composite gadget; reverting to serial" >&2
        apply_serial
        exit 1
    fi
    start_usb_net
    echo "composite" > "$MODE_FILE"
    echo "USB gadget switched to: composite (RNDIS ${USB_IP}/24 + ACM ttyGS0)"
}

show_status() {
    echo "mode_file: $(cat "$MODE_FILE" 2>/dev/null || echo serial)"
    echo "share:     $(cat "$SHARE_FILE" 2>/dev/null || echo off)"
    echo "udc_state: $(cat "/sys/class/udc/$UDC/state" 2>/dev/null || echo unknown)"
    echo "udc_func:  $(cat "/sys/class/udc/$UDC/function" 2>/dev/null || echo none)"
    echo "udc_speed: $(cat "/sys/class/udc/$UDC/current_speed" 2>/dev/null || echo unknown)"
    [ -c /dev/ttyGS0 ] && echo "ttyGS0:    present" || echo "ttyGS0:    absent"
    ip -4 -brief addr show "$USB_IF" 2>/dev/null || echo "usb0:      absent"
    [ -f "$DNSMASQ_PID" ] && kill -0 "$(cat "$DNSMASQ_PID")" 2>/dev/null && echo "dnsmasq:   running" || echo "dnsmasq:   stopped"
}

case "${1:-status}" in
    serial)
        apply_serial
        ;;
    composite|rndis)
        apply_composite
        ;;
    share)
        case "${2:-status}" in
            on|enable)
                echo "on" > "$SHARE_FILE"
                [ -d "/sys/class/net/$USB_IF" ] && start_usb_net || true
                echo "USB internet sharing: on"
                ;;
            off|disable)
                echo "off" > "$SHARE_FILE"
                stop_usb_net
                [ -d "/sys/class/net/$USB_IF" ] && start_usb_net || true
                echo "USB internet sharing: off (SSH/LAN only at $USB_IP)"
                ;;
            *)
                echo "USB internet sharing: $(cat "$SHARE_FILE" 2>/dev/null || echo off)"
                ;;
        esac
        ;;
    boot)
        m="$(cat "$MODE_FILE" 2>/dev/null || echo serial)"
        if [ "$m" = "composite" ]; then
            apply_composite || apply_serial
        fi
        ;;
    status|*)
        show_status
        ;;
esac
