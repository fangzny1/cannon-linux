#!/bin/bash
# Bootstrap MT6853 CONNSYS + gen4m Wi-Fi firmware (strictly read-only from
# stock nvdata & super/vendor partitions), bind 18002000.consys, and start iwd.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

FW_DIR=/lib/firmware
MTK_DIR=/lib/firmware/mediatek/mt6853
mkdir -p "$MTK_DIR" /etc/iwd /var/lib/iwd /var/log

log() {
    echo "[cannon-wifi] $*"
    echo "WIFI: $*" > /dev/kmsg 2>/dev/null || true
}

find_part_by_name() {
    local target="$1"
    for u in /sys/block/sd*/sd**/uevent; do
        [ -r "$u" ] || continue
        if grep -qx "PARTNAME=$target" "$u" 2>/dev/null; then
            local dev=$(awk -F= '$1=="DEVNAME"{print "/dev/"$2}' "$u")
            [ -b "$dev" ] && { echo "$dev"; return 0; }
        fi
    done
    return 1
}

# 1. Extract factory Wi-Fi NVRAM (MAC + RF calibration) from nvdata (read-only)
if [ ! -s "$MTK_DIR/WIFI" ]; then
    NV_DEV=$(find_part_by_name nvdata || true)
    if [ -n "$NV_DEV" ]; then
        mkdir -p /run/mnt-nvdata
        if mount -t ext4 -o ro,noload "$NV_DEV" /run/mnt-nvdata 2>/dev/null || \
           mount -o ro "$NV_DEV" /run/mnt-nvdata 2>/dev/null; then
            if [ -s /run/mnt-nvdata/APCFG/APRDEB/WIFI ]; then
                cp /run/mnt-nvdata/APCFG/APRDEB/WIFI "$MTK_DIR/WIFI"
                log "extracted NVRAM WIFI from $NV_DEV ($(wc -c < "$MTK_DIR/WIFI") bytes)"
            else
                log "nvdata mounted ($NV_DEV) but APCFG/APRDEB/WIFI not found"
            fi
            if [ -s /run/mnt-nvdata/APCFG/APRDEB/BT_Addr ] && [ ! -s "$MTK_DIR/BT_Addr" ]; then
                cp /run/mnt-nvdata/APCFG/APRDEB/BT_Addr "$MTK_DIR/BT_Addr"
                log "extracted BT_Addr from $NV_DEV ($(wc -c < "$MTK_DIR/BT_Addr") bytes)"
            fi
            umount /run/mnt-nvdata 2>/dev/null || true
        fi
        rmdir /run/mnt-nvdata 2>/dev/null || true
    fi
fi

# 2. Extract CONNSYS & Wi-Fi firmware blobs from stock super/vendor (read-only)
if [ ! -s "$MTK_DIR/soc2_0_ram_mcu_3c_1_hdr.bin" ] || ! ls "$FW_DIR"/WIFI_RAM_CODE_soc2_0* >/dev/null 2>&1; then
    SUPER_DEV=$(find_part_by_name super || true)
    if [ -n "$SUPER_DEV" ]; then
        EXT=$(python3 - "$SUPER_DEV" <<'PY' 2>/dev/null || true
import struct, sys
with open(sys.argv[1], 'rb') as f:
    for off in (8192, 12288):
        f.seek(off)
        hdr = f.read(256)
        if struct.unpack_from('<I', hdr, 0)[0] == 0x414C5030:
            hsz = struct.unpack_from('<I', hdr, 8)[0]
            tsize = struct.unpack_from('<I', hdr, 44)[0]
            p_off, p_num, p_esz = struct.unpack_from('<III', hdr, 80)
            e_off, e_num, e_esz = struct.unpack_from('<III', hdr, 92)
            f.seek(off + hsz)
            tbl = f.read(tsize)
            exts = [struct.unpack_from('<QIQI', tbl, e_off + i * e_esz) for i in range(e_num)]
            for i in range(p_num):
                base = p_off + i * p_esz
                name = tbl[base:base+36].split(b'\x00', 1)[0].decode(errors='replace')
                if name in ('vendor', 'vendor_a'):
                    _, first_ext, num_ext, _ = struct.unpack_from('<IIII', tbl, base + 36)
                    if num_ext >= 1:
                        sz, _, off_sec, _ = exts[first_ext]
                        print(f"{off_sec*512} {sz*512}")
                        sys.exit(0)
PY
)
        if [ -n "$EXT" ]; then
            V_OFF=${EXT%% *}
            V_SZ=${EXT##* }
            mkdir -p /run/mnt-svendor
            LOOP=$(losetup -f -r --show -o "$V_OFF" --sizelimit "$V_SZ" "$SUPER_DEV" 2>/dev/null || true)
            if [ -n "$LOOP" ]; then
                if mount -t ext4 -o ro,noload "$LOOP" /run/mnt-svendor 2>/dev/null || \
                   mount -t erofs -o ro "$LOOP" /run/mnt-svendor 2>/dev/null || \
                   mount -o ro "$LOOP" /run/mnt-svendor 2>/dev/null; then
                    for pat in 'soc2_0*' 'WIFI_RAM_CODE*' 'wifi.cfg' 'txpowerctrl*' 'WMT_SOC.cfg' 'mtsoc*'; do
                        for f in /run/mnt-svendor/firmware/$pat /run/mnt-svendor/etc/wifi/$pat; do
                            [ -f "$f" ] || continue
                            cp -f "$f" "$FW_DIR/" 2>/dev/null || true
                            cp -f "$f" "$MTK_DIR/" 2>/dev/null || true
                        done
                    done
                    log "extracted vendor firmware from $SUPER_DEV ($V_OFF+$V_SZ)"
                    umount /run/mnt-svendor 2>/dev/null || true
                fi
                losetup -d "$LOOP" 2>/dev/null || true
            fi
            rmdir /run/mnt-svendor 2>/dev/null || true
        fi
    fi

    # Ensure expected filenames match mtk-consys.c (3c) and gen4m soc2_2x2 (3_1)
    for role in mcu bt wifi; do
        if [ ! -s "$MTK_DIR/soc2_0_ram_${role}_3c_1_hdr.bin" ]; then
            cand=$(ls "$MTK_DIR"/soc2_0_ram_${role}_*_hdr.bin 2>/dev/null | head -n 1 || true)
            [ -n "$cand" ] && ln -sf "$(basename "$cand")" "$MTK_DIR/soc2_0_ram_${role}_3c_1_hdr.bin"
        fi
    done
    if [ ! -s "$FW_DIR/WIFI_RAM_CODE_soc2_0_3_1.bin" ]; then
        cand=$(ls "$FW_DIR"/WIFI_RAM_CODE_soc2_0_3*.bin "$FW_DIR"/WIFI_RAM_CODE_soc2_0*.bin 2>/dev/null | head -n 1 || true)
        [ -n "$cand" ] && ln -sf "$(basename "$cand")" "$FW_DIR/WIFI_RAM_CODE_soc2_0_3_1.bin"
    fi
fi

# 3. Configure iwd + lightweight resolvconf helper (no systemd-resolved)
if [ ! -f /etc/iwd/main.conf ]; then
    cat > /etc/iwd/main.conf <<'EOF'
[General]
EnableNetworkConfiguration=true

[Network]
NameResolvingService=resolvconf

[Rank]
BandModifier5GHz=2.0
EOF
fi

if [ ! -x /usr/bin/resolvconf ]; then
    cat > /usr/bin/resolvconf <<'EOF'
#!/bin/sh
# Minimal resolvconf shim for iwd without systemd-resolved
case "$1" in
  -a)
    mkdir -p /run/resolvconf
    cat > "/run/resolvconf/${2:-default}"
    cat /run/resolvconf/* > /etc/resolv.conf 2>/dev/null
    ;;
  -d)
    rm -f "/run/resolvconf/${2:-default}"
    cat /run/resolvconf/* > /etc/resolv.conf 2>/dev/null || true
    ;;
esac
exit 0
EOF
    chmod +x /usr/bin/resolvconf
fi

# 4. Mount debugfs (used by mtk_wlan_consys) and enable IP forwarding for Waydroid NAT
mkdir -p /sys/kernel/debug
mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
echo 1 > /proc/sys/net/ipv4/ip_forward 2>/dev/null || true
ip link set lo up 2>/dev/null || true

# 5. Bind MT6853 CONNSYS now that /lib/firmware is mounted
if [ -e /sys/bus/platform/devices/18002000.consys ] && \
   [ ! -e /sys/bus/platform/drivers/mtk-consys/18002000.consys ] && \
   [ -s "$MTK_DIR/soc2_0_ram_mcu_3c_1_hdr.bin" ]; then
    log "binding 18002000.consys"
    echo 18002000.consys > /sys/bus/platform/drivers/mtk-consys/bind 2>/dev/null || \
        log "18002000.consys bind returned $?"
fi

# 6. Wait for gen4m deferred power-on (after btmtkuart CONNSYS bootstrap completes)
#    Do NOT concurrently poke debugfs power=1 while mtk_wland_thread is retrying.
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
    [ -d /sys/class/net/wlan0 ] && break
    sleep 1
done

if [ -d /sys/class/net/wlan0 ]; then
    log "wlan0 is UP and ready!"
else
    log "wlan0 not present after 12s (deferred retries may still be running; check dmesg)"
fi

# 7. Start iwd daemon (Denial Settings natively speaks net.connman.iwd over D-Bus)
if [ -x /usr/lib/iwd/iwd ] && ! pidof iwd >/dev/null 2>&1; then
    ip link set wlan1 down 2>/dev/null || true
    /usr/lib/iwd/iwd -i wlan0 > /var/log/iwd.log 2>&1 &
    log "started iwd daemon pid=$!"
fi

# 8. Start bluetoothd daemon (Denial Settings natively speaks org.bluez over D-Bus)
if [ -x /usr/lib/bluetooth/bluetoothd ] && ! pidof bluetoothd >/dev/null 2>&1; then
    mkdir -p /etc/bluetooth
    [ -f /etc/bluetooth/main.conf ] || printf '[Policy]\nAutoEnable=true\n' > /etc/bluetooth/main.conf
    /usr/lib/bluetooth/bluetoothd > /var/log/bluetoothd.log 2>&1 &
    log "started bluetoothd daemon pid=$!"
fi
