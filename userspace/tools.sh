#!/bin/sh
# Phone-side control tool for cannon Linux (SSH + Wi-Fi Hotspot + v2ray).
# Usage:
#   tools                                          -> interactive menu
#   tools ssh {status|on|off|restart|enable|disable|pass}
#   tools hotspot {status|on|off|restart|band|ssid|pass|set}
#   tools v2ray [on|off|status|test]

AUTOSTART_FLAG=/etc/cannon-ssh-autostart
SSHD_BIN=/usr/bin/sshd

HS_CONF=/etc/cannon-hotspot.conf
HS_AUTOSTART_FLAG=/etc/cannon-hotspot-autostart
HS_ONCE_FLAG=/etc/cannon-hotspot-once
HS_HOSTAPD_CONF=/run/cannon-hostapd.conf
HS_HOSTAPD_PID=/run/cannon-hostapd.pid
HS_HOSTAPD_LOG=/var/log/cannon-hostapd.log
HS_DNSMASQ_PID=/run/cannon-hotspot-dnsmasq.pid
HS_DNSMASQ_LEASES=/run/cannon-hotspot-dnsmasq.leases
HS_DNSMASQ_LOG=/var/log/cannon-hotspot-dnsmasq.log
HS_ADBLOCK_FLAG=/etc/cannon-hotspot-adblock
HS_ADBLOCK_FILE=/etc/cannon-adblock.conf
HS_ADBLOCK_URL="https://anti-ad.net/anti-ad-for-dnsmasq.conf"

hs_load_conf() {
    HS_IFACE=ap0
    HS_SSID="Cannon-Linux"
    HS_PASS="12345678"
    HS_BAND="2.4g"
    HS_CHANNEL="6"
    HS_IP="192.168.50.1"
    HS_RANGE_START="192.168.50.10"
    HS_RANGE_END="192.168.50.100"
    if [ -f "$HS_CONF" ]; then
        . "$HS_CONF"
    fi
}

hs_save_conf() {
    cat > "$HS_CONF" << EOF
HS_IFACE="$HS_IFACE"
HS_SSID="$HS_SSID"
HS_PASS="$HS_PASS"
HS_BAND="$HS_BAND"
HS_CHANNEL="$HS_CHANNEL"
HS_IP="$HS_IP"
HS_RANGE_START="$HS_RANGE_START"
HS_RANGE_END="$HS_RANGE_END"
EOF
    chmod 600 "$HS_CONF"
}

hs_pid() {
    if [ -f "$HS_HOSTAPD_PID" ]; then
        p=$(cat "$HS_HOSTAPD_PID" 2>/dev/null || true)
        if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then
            echo "$p"
            return 0
        fi
    fi
    pgrep -o -f "hostapd.*$HS_HOSTAPD_CONF" 2>/dev/null || true
}

wlan_channel() {
    freq=$(iw dev wlan0 link 2>/dev/null | awk '/freq:/{print int($2); exit}')
    [ -n "$freq" ] || return 0
    if [ "$freq" -ge 5180 ] && [ "$freq" -le 5825 ]; then
        echo $(( (freq - 5000) / 5 ))
    elif [ "$freq" -ge 2412 ] && [ "$freq" -le 2472 ]; then
        echo $(( (freq - 2407) / 5 ))
    elif [ "$freq" -eq 2484 ]; then
        echo 14
    fi
}

hs_write_hostapd_conf() {
    basic="${1:-0}"
    sta_ch=$(wlan_channel || true)
    ht_extra=""
    vht_extra=""
    if [ "$HS_BAND" = "5g" ]; then
        hw_mode="a"
        ch="${HS_CHANNEL:-36}"
        case "$sta_ch" in
            36|40|44|48|149|153|157|161|165) ch="$sta_ch" ;;
        esac
        case "$ch" in
            36|40|44|48|149|153|157|161|165) : ;;
            *) ch="36" ;;
        esac
        ieee_extra="ieee80211ac=1"
        if [ "$basic" != "1" ]; then
            case "$ch" in
                36|40|44|48)
                    ht_extra="ht_capab=[SHORT-GI-20]"
                    vht_extra="vht_oper_chwidth=1
vht_oper_centr_freq_seg0_idx=42
vht_capab=[SHORT-GI-80][RXLDPC][TX-STBC-2BY1]" ;;
                149|153|157|161)
                    ht_extra="ht_capab=[SHORT-GI-20]"
                    vht_extra="vht_oper_chwidth=1
vht_oper_centr_freq_seg0_idx=155
vht_capab=[SHORT-GI-80][RXLDPC][TX-STBC-2BY1]" ;;
            esac
        fi
    else
        hw_mode="g"
        ch="${HS_CHANNEL:-6}"
        case "$sta_ch" in
            1|2|3|4|5|6|7|8|9|10|11|12|13) ch="$sta_ch" ;;
        esac
        case "$ch" in
            1|2|3|4|5|6|7|8|9|10|11|12|13) : ;;
            *) ch="6" ;;
        esac
        ieee_extra=""
        if [ "$basic" != "1" ]; then
            ht_extra="ht_capab=[SHORT-GI-20]"
        fi
    fi

    cat > "$HS_HOSTAPD_CONF" << EOF
interface=$HS_IFACE
driver=nl80211
ssid=$HS_SSID
hw_mode=$hw_mode
channel=$ch
ieee80211n=1
$ht_extra
$ieee_extra
$vht_extra
wmm_enabled=1
auth_algs=1
wpa=2
wpa_passphrase=$HS_PASS
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
EOF
    chmod 600 "$HS_HOSTAPD_CONF"
}

hs_adblock_state() {
    v=$(cat "$HS_ADBLOCK_FLAG" 2>/dev/null || echo off)
    [ "$v" = "on" ] && echo on || echo off
}

hs_adblock_update() {
    echo "正在更新去广告规则 ($HS_ADBLOCK_URL) ..."
    tmp="/tmp/cannon-adblock.tmp"
    rm -f "$tmp"
    if ! curl -fsSL --max-time 90 -o "$tmp" "$HS_ADBLOCK_URL"; then
        echo "下载失败，已保留旧规则"
        rm -f "$tmp"
        return 1
    fi
    # Basic whitelist guard for common services
    grep -viE '(weixin\.qq\.com|qpic\.cn|steampowered\.com|steamcontent\.com|github\.com|bilibili\.com|hdslb\.com)' "$tmp" > "${tmp}.clean"
    mv "${tmp}.clean" "$tmp"
    if grep -q '^address=/' "$tmp"; then
        dnsmasq --test --conf-file="$tmp" >/dev/null 2>&1 || { echo "规则语法校验失败"; rm -f "$tmp"; return 1; }
    fi
    mv "$tmp" "$HS_ADBLOCK_FILE"
    echo "已更新: $(wc -l < "$HS_ADBLOCK_FILE") 行 -> $HS_ADBLOCK_FILE"
}

hs_adblock_cmd() {
    case "${1:-status}" in
        on|enable)
            if [ ! -s "$HS_ADBLOCK_FILE" ]; then
                echo "未找到规则文件，先执行下载..."
                hs_adblock_update || return 1
            fi
            echo on > "$HS_ADBLOCK_FLAG"
            echo "已开启 DNS 去广告（重启热点生效: tools hotspot restart）"
            ;;
        off|disable)
            echo off > "$HS_ADBLOCK_FLAG"
            echo "已关闭 DNS 去广告（重启热点生效: tools hotspot restart）"
            ;;
        update)
            hs_adblock_update
            ;;
        status|"")
            st=$(hs_adblock_state)
            if [ -s "$HS_ADBLOCK_FILE" ]; then
                cnt=$(grep -cvE '^(#|$)' "$HS_ADBLOCK_FILE" 2>/dev/null || echo 0)
            else
                cnt=0
            fi
            echo "DNS 去广告: $st (规则条目: $cnt, 文件: $HS_ADBLOCK_FILE)"
            ;;
        *)
            echo "用法: tools hotspot adblock {status|on|off|update}"
            return 1
            ;;
    esac
}

hs_apply_sysctl() {
    sysctl -qw \
        net.core.default_qdisc=fq \
        net.ipv4.tcp_congestion_control=bbr \
        net.core.rmem_max=16777216 \
        net.core.wmem_max=16777216 \
        net.core.rmem_default=262144 \
        net.core.wmem_default=262144 \
        net.core.netdev_max_backlog=4096 \
        net.ipv4.tcp_rmem="4096 131072 16777216" \
        net.ipv4.tcp_wmem="4096 65536 16777216" \
        net.ipv4.tcp_fastopen=3 \
        net.ipv4.tcp_mtu_probing=1 2>/dev/null || true
}

hs_start() {
    hs_load_conf
    if ! command -v hostapd >/dev/null 2>&1; then
        echo "错误: 未安装 hostapd"
        return 1
    fi
    if [ ! -e "/sys/class/net/$HS_IFACE" ]; then
        echo "错误: 网卡接口 $HS_IFACE 不存在"
        return 1
    fi
    if [ "${#HS_PASS}" -lt 8 ]; then
        echo "错误: WPA2 密码至少需要 8 位"
        return 1
    fi
    if [ -n "$(hs_pid)" ]; then
        echo "热点已在运行 (PID $(hs_pid), $HS_SSID, $HS_BAND ch $HS_CHANNEL)"
        return 0
    fi

    hs_save_conf
    hs_write_hostapd_conf

    ip link set "$HS_IFACE" up 2>/dev/null || true
    ip addr flush dev "$HS_IFACE" 2>/dev/null || true
    ip addr add "$HS_IP/24" dev "$HS_IFACE" 2>/dev/null || true

    rm -f "$HS_HOSTAPD_PID"
    hostapd -B -P "$HS_HOSTAPD_PID" "$HS_HOSTAPD_CONF" > "$HS_HOSTAPD_LOG" 2>&1
    sleep 1
    pid=$(hs_pid)
    if [ -z "$pid" ]; then
        echo "高带宽参数启动失败，自动回退基础模式重试..."
        hs_write_hostapd_conf 1
        hostapd -B -P "$HS_HOSTAPD_PID" "$HS_HOSTAPD_CONF" > "$HS_HOSTAPD_LOG" 2>&1
        sleep 1
        pid=$(hs_pid)
    fi
    if [ -z "$pid" ]; then
        echo "热点启动失败 ($HS_BAND ch $HS_CHANNEL)，日志:"
        cat "$HS_HOSTAPD_LOG" 2>/dev/null || true
        return 1
    fi

    # Start scoped dnsmasq DHCP + local caching DNS server on ap0
    if command -v dnsmasq >/dev/null 2>&1; then
        if [ -f "$HS_DNSMASQ_PID" ]; then
            kill "$(cat "$HS_DNSMASQ_PID" 2>/dev/null)" 2>/dev/null || true
            rm -f "$HS_DNSMASQ_PID"
        fi
        dnsmasq_conf_arg="--conf-file=/dev/null"
        adblock_extra=""
        if [ "$(hs_adblock_state)" = "on" ] && [ -s "$HS_ADBLOCK_FILE" ]; then
            if grep -q '^address=/' "$HS_ADBLOCK_FILE" 2>/dev/null; then
                if dnsmasq --test --conf-file="$HS_ADBLOCK_FILE" >/dev/null 2>&1; then
                    dnsmasq_conf_arg="--conf-file=$HS_ADBLOCK_FILE"
                fi
            else
                adblock_extra="--addn-hosts=$HS_ADBLOCK_FILE"
            fi
        fi
        # shellcheck disable=SC2086
        dnsmasq $dnsmasq_conf_arg $adblock_extra --interface="$HS_IFACE" --bind-interfaces \
            --listen-address="$HS_IP" \
            --dhcp-range="$HS_RANGE_START,$HS_RANGE_END,255.255.255.0,12h" \
            --dhcp-option="option:router,$HS_IP" \
            --dhcp-option="option:dns-server,$HS_IP" \
            --cache-size=1024 --min-cache-ttl=300 --neg-ttl=60 \
            --dns-forward-max=300 --all-servers \
            --dhcp-leasefile="$HS_DNSMASQ_LEASES" \
            --pid-file="$HS_DNSMASQ_PID" \
            --log-facility="$HS_DNSMASQ_LOG" 2>/dev/null || true
    fi

    hs_apply_sysctl

    # Best-effort IPv4 NAT forwarding + TCP MSS clamping if wlan0 is up
    if [ -e /sys/class/net/wlan0 ]; then
        echo 1 > /proc/sys/net/ipv4/ip_forward 2>/dev/null || true
        iptables -t nat -C POSTROUTING -s 192.168.50.0/24 -o wlan0 -j MASQUERADE 2>/dev/null || \
            iptables -t nat -A POSTROUTING -s 192.168.50.0/24 -o wlan0 -j MASQUERADE 2>/dev/null || true
        iptables -C FORWARD -i "$HS_IFACE" -o wlan0 -j ACCEPT 2>/dev/null || \
            iptables -A FORWARD -i "$HS_IFACE" -o wlan0 -j ACCEPT 2>/dev/null || true
        iptables -C FORWARD -i wlan0 -o "$HS_IFACE" -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || \
            iptables -A FORWARD -i wlan0 -o "$HS_IFACE" -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || true
        iptables -t mangle -C FORWARD -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu 2>/dev/null || \
            iptables -t mangle -A FORWARD -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu 2>/dev/null || true
    fi

    echo "热点已开启: SSID=$HS_SSID 频段=$HS_BAND 信道=${ch:-$HS_CHANNEL} 网关=$HS_IP (PID $pid)"
}

hs_stop() {
    hs_load_conf
    p=$(hs_pid)
    if [ -n "$p" ]; then
        kill "$p" 2>/dev/null || true
    fi
    pkill -f "hostapd.*$HS_HOSTAPD_CONF" 2>/dev/null || true
    rm -f "$HS_HOSTAPD_PID"
    if [ -f "$HS_DNSMASQ_PID" ]; then
        kill "$(cat "$HS_DNSMASQ_PID" 2>/dev/null)" 2>/dev/null || true
        rm -f "$HS_DNSMASQ_PID"
    fi
    iptables -t nat -D POSTROUTING -s 192.168.50.0/24 -o wlan0 -j MASQUERADE 2>/dev/null || true
    iptables -D FORWARD -i "$HS_IFACE" -o wlan0 -j ACCEPT 2>/dev/null || true
    iptables -D FORWARD -i wlan0 -o "$HS_IFACE" -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null || true
    iptables -t mangle -D FORWARD -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu 2>/dev/null || true
    ip addr flush dev "$HS_IFACE" 2>/dev/null || true
    echo "热点已关闭"
}

hs_autostart() {
    v=$(cat "$HS_AUTOSTART_FLAG" 2>/dev/null || echo off)
    [ "$v" = "on" ] && echo on || echo off
}

hs_once() {
    [ -f "$HS_ONCE_FLAG" ] && echo yes || echo no
}

hs_boot() {
    do_start=0
    if [ -f "$HS_ONCE_FLAG" ]; then
        rm -f "$HS_ONCE_FLAG"
        do_start=1
        echo "[cannon-hotspot-boot] one-shot flag detected, enabling hotspot for this boot"
    elif [ "$(hs_autostart)" = "on" ]; then
        do_start=1
        echo "[cannon-hotspot-boot] autostart=on, enabling hotspot"
    fi
    [ "$do_start" = "1" ] || return 0
    for _ in $(seq 1 40); do
        [ -e /sys/class/net/ap0 ] && break
        sleep 1
    done
    # Give iwd a couple seconds to settle so STA+AP coexist smoothly
    sleep 3
    hs_start
}

hs_status() {
    hs_load_conf
    p=$(hs_pid)
    auto=$(hs_autostart)
    once=$(hs_once)
    echo "=== 热点状态 ==="
    if [ -n "$p" ]; then
        echo "运行状态: 运行中 (PID $p)"
    else
        echo "运行状态: 已停止"
    fi
    echo "开机自启: $auto | 下次重启临时开启(仅一次): $once | 去广告: $(hs_adblock_state)"
    echo "接口: $HS_IFACE | 名称(SSID): $HS_SSID | 密码: $HS_PASS"
    echo "频段: $HS_BAND | 信道: $HS_CHANNEL | 网关: $HS_IP"
    if [ -f "$HS_DNSMASQ_LEASES" ] && [ -s "$HS_DNSMASQ_LEASES" ]; then
        echo "已连接设备:"
        awk '{print "  " $3 " (" $2 ") " $4}' "$HS_DNSMASQ_LEASES"
    fi
}

hs_cmd() {
    hs_load_conf
    case "${1:-status}" in
        on|start)   hs_start; hs_status ;;
        off|stop)   hs_stop; hs_status ;;
        restart)    hs_stop; sleep 0.5; hs_start; hs_status ;;
        enable)     echo on > "$HS_AUTOSTART_FLAG"; echo "已开启热点开机自启" ;;
        disable)    echo off > "$HS_AUTOSTART_FLAG"; rm -f "$HS_ONCE_FLAG"; echo "已关闭热点开机自启" ;;
        once)       echo on > "$HS_ONCE_FLAG"; echo "已预约：下次重启后临时自动开启热点（仅生效一次）" ;;
        reboot)
            echo on > "$HS_ONCE_FLAG"
            echo "已预约下次重启临时自动开启热点，正在重启..."
            sync
            reboot -f >/dev/null 2>&1 || echo b > /proc/sysrq-trigger
            ;;
        boot)       hs_boot ;;
        adblock|ad) shift; hs_adblock_cmd "$@" ;;
        status|"")  hs_status ;;
        band)
            case "${2:-}" in
                2.4|2.4g|2.4G|2g) HS_BAND="2.4g"; HS_CHANNEL="${3:-6}" ;;
                5|5g|5G)          HS_BAND="5g"; HS_CHANNEL="${3:-36}" ;;
                *) echo "用法: tools hotspot band {2.4g|5g} [信道]"; return 1 ;;
            esac
            hs_save_conf
            echo "已设置频段=$HS_BAND 信道=$HS_CHANNEL（重启热点生效）"
            ;;
        ssid)
            if [ -z "${2:-}" ]; then echo "用法: tools hotspot ssid <名称>"; return 1; fi
            HS_SSID="$2"
            hs_save_conf
            echo "已设置 SSID=$HS_SSID（重启热点生效）"
            ;;
        pass|password)
            if [ -z "${2:-}" ] || [ "${#2}" -lt 8 ]; then
                echo "用法: tools hotspot pass <至少8位密码>"
                return 1
            fi
            HS_PASS="$2"
            hs_save_conf
            echo "已更新热点密码（重启热点生效）"
            ;;
        set)
            if [ -z "${2:-}" ] || [ -z "${3:-}" ]; then
                echo "用法: tools hotspot set <SSID> <密码(>=8位)> [2.4g|5g] [信道]"
                return 1
            fi
            if [ "${#3}" -lt 8 ]; then echo "错误: 密码至少需要 8 位"; return 1; fi
            HS_SSID="$2"
            HS_PASS="$3"
            if [ -n "${4:-}" ]; then
                case "$4" in
                    2.4|2.4g|2.4G|2g) HS_BAND="2.4g"; HS_CHANNEL="${5:-6}" ;;
                    5|5g|5G)          HS_BAND="5g"; HS_CHANNEL="${5:-36}" ;;
                esac
            fi
            hs_save_conf
            echo "已保存热点配置: SSID=$HS_SSID 频段=$HS_BAND 信道=$HS_CHANNEL"
            ;;
        *)
            echo "用法: tools hotspot {status|on|off|restart|enable|disable|once|reboot|adblock|band|ssid|pass|set}"
            return 1
            ;;
    esac
}

ssh_autostart() {
    v=$(cat "$AUTOSTART_FLAG" 2>/dev/null || echo on)
    [ "$v" = "off" ] && echo off || echo on
}

ssh_pid() {
    pgrep -o -f '^sshd: /usr/bin/sshd|^/usr/bin/sshd' 2>/dev/null || true
}

wlan_ip() {
    if command -v ip >/dev/null 2>&1; then
        ip -4 -o addr show wlan0 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n1
    fi
}

ssh_start() {
    if [ ! -x "$SSHD_BIN" ]; then
        echo "错误: 未安装 openssh ($SSHD_BIN)"
        return 1
    fi
    if [ -n "$(ssh_pid)" ]; then
        echo "SSH 已在运行 (PID $(ssh_pid))"
        return 0
    fi
    mkdir -p /run/sshd
    [ -f /etc/ssh/ssh_host_ed25519_key ] || ssh-keygen -A >/dev/null 2>&1 || true
    "$SSHD_BIN" >/var/log/sshd.log 2>&1
    sleep 0.3
    pid=$(ssh_pid)
    if [ -n "$pid" ]; then
        echo "SSH 已启动 (PID $pid)"
    else
        echo "SSH 启动失败，查看 /var/log/sshd.log"
        cat /var/log/sshd.log 2>/dev/null || true
        return 1
    fi
}

ssh_stop() {
    if [ -z "$(ssh_pid)" ]; then
        echo "SSH 未在运行"
        return 0
    fi
    pkill -f '^sshd: /usr/bin/sshd|^/usr/bin/sshd' 2>/dev/null || true
    sleep 0.3
    echo "SSH 已关闭"
}

ssh_restart() {
    ssh_stop
    ssh_start
}

ssh_status() {
    pid=$(ssh_pid)
    ip=$(wlan_ip)
    auto=$(ssh_autostart)
    echo "=== SSH 状态 ==="
    if [ -n "$pid" ]; then
        echo "运行状态: 运行中 (PID $pid)"
    else
        echo "运行状态: 已停止"
    fi
    echo "开机自启: $auto"
    if [ -n "$ip" ]; then
        echo "连接命令: ssh root@$ip"
    else
        echo "Wi-Fi IP: 未获取到（请先连接 Wi-Fi）"
    fi
}

ssh_cmd() {
    case "${1:-status}" in
        on|start)      ssh_start; ssh_status ;;
        off|stop)      ssh_stop; ssh_status ;;
        restart)       ssh_restart; ssh_status ;;
        enable)        echo on > "$AUTOSTART_FLAG"; echo "已开启 SSH 开机自启" ;;
        disable)       echo off > "$AUTOSTART_FLAG"; echo "已关闭 SSH 开机自启" ;;
        status|"")     ssh_status ;;
        pass|passwd)   passwd root ;;
        *)
            echo "用法: tools ssh {status|on|off|restart|enable|disable|pass}"
            return 1
            ;;
    esac
}

usb_cmd() {
    if [ ! -x /usr/local/bin/cannon-usb-gadget ]; then
        echo "未找到 /usr/local/bin/cannon-usb-gadget"
        return 1
    fi
    case "${1:-status}" in
        status|"")     /usr/local/bin/cannon-usb-gadget status ;;
        serial)        /usr/local/bin/cannon-usb-gadget serial ;;
        composite|rndis) /usr/local/bin/cannon-usb-gadget composite ;;
        share)         shift; /usr/local/bin/cannon-usb-gadget share "$@" ;;
        boot)          /usr/local/bin/cannon-usb-gadget boot ;;
        *)
            echo "用法: tools usb {status|serial|composite|share on|share off}"
            return 1
            ;;
    esac
}

menu() {
    while true; do
        echo ""
        ssh_status
        hs_status
        [ -x /usr/local/bin/cannon-usb-gadget ] && echo "USB: $(cat /etc/cannon-usb-mode 2>/dev/null || echo serial) (共享: $(cat /etc/cannon-usb-share 2>/dev/null || echo off))"
        echo "----------------"
        echo "1) 开启 SSH         2) 关闭 SSH        3) 重启 SSH"
        echo "4) 开启 SSH 自启    5) 关闭 SSH 自启   6) 改 root 密码"
        echo "7) 开启热点         8) 关闭热点        9) 重启热点"
        echo "10) 切 2.4GHz 热点  11) 切 5GHz 热点   12) 设置热点名称/密码"
        echo "13) 预约重启开热点  14) 热点自启开关   15) 立即重启(带临时热点)"
        echo "17) USB 复合网卡    18) USB 纯串口     19) USB 网络共享开关"
        if [ -x /usr/local/bin/v2ray ]; then
            echo "16) v2ray 开关"
        fi
        echo "0) 退出"
        printf "请选择: "
        read -r choice || exit 0
        case "$choice" in
            1) ssh_start ;;
            2) ssh_stop ;;
            3) ssh_restart ;;
            4) echo on > "$AUTOSTART_FLAG"; echo "已开启 SSH 开机自启" ;;
            5) echo off > "$AUTOSTART_FLAG"; echo "已关闭 SSH 开机自启" ;;
            6) passwd root ;;
            7) hs_start ;;
            8) hs_stop ;;
            9) hs_stop; sleep 0.5; hs_start ;;
            10) hs_load_conf; HS_BAND="2.4g"; HS_CHANNEL="6"; hs_save_conf; echo "已切为 2.4GHz ch6（选 9 重启生效）" ;;
            11) hs_load_conf; HS_BAND="5g"; HS_CHANNEL="36"; hs_save_conf; echo "已切为 5GHz ch36（选 9 重启生效）" ;;
            12)
                hs_load_conf
                printf "新 SSID [%s]: " "$HS_SSID"; read -r nssid
                [ -n "$nssid" ] && HS_SSID="$nssid"
                printf "新密码(>=8位) [%s]: " "$HS_PASS"; read -r npass
                if [ -n "$npass" ]; then
                    if [ "${#npass}" -lt 8 ]; then echo "密码至少 8 位"; continue; fi
                    HS_PASS="$npass"
                fi
                hs_save_conf
                echo "已保存（选 9 重启热点生效）"
                ;;
            13) echo on > "$HS_ONCE_FLAG"; echo "已预约：下次重启后临时自动开启热点（仅生效一次）" ;;
            14)
                if [ "$(hs_autostart)" = "on" ]; then
                    echo off > "$HS_AUTOSTART_FLAG"; echo "已关闭热点开机自启"
                else
                    echo on > "$HS_AUTOSTART_FLAG"; echo "已开启热点开机自启"
                fi
                ;;
            15)
                echo on > "$HS_ONCE_FLAG"
                echo "已预约下次重启临时自动开启热点，正在重启..."
                sync
                reboot -f >/dev/null 2>&1 || echo b > /proc/sysrq-trigger
                ;;
            16) [ -x /usr/local/bin/v2ray ] && /usr/local/bin/v2ray ;;
            17) usb_cmd composite ;;
            18) usb_cmd serial ;;
            19)
                if [ "$(cat /etc/cannon-usb-share 2>/dev/null || echo off)" = "on" ]; then
                    usb_cmd share off
                else
                    usb_cmd share on
                fi
                ;;
            0|q|exit) exit 0 ;;
            *) echo "无效选项" ;;
        esac
    done
}

case "${1:-}" in
    "")          menu ;;
    ssh)         shift; ssh_cmd "$@" ;;
    hotspot|ap)  shift; hs_cmd "$@" ;;
    usb)         shift; usb_cmd "$@" ;;
    v2ray)       shift; exec /usr/local/bin/v2ray "$@" ;;
    -h|--help|help)
        echo "用法:"
        echo "  tools                                          交互菜单"
        echo "  tools ssh {status|on|off|restart|enable|disable|pass}"
        echo "  tools hotspot {status|on|off|restart|enable|disable|once|reboot|adblock|band|ssid|pass|set}"
        echo "  tools usb {status|serial|composite|share on|share off}"
        echo "  tools v2ray [on|off|status|test]"
        ;;
    *)
        ssh_cmd "$@"
        ;;
esac
