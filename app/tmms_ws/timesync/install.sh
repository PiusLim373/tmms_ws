#!/bin/bash
# Installs the pc5 boot time sync. Run on pc5 host (not in a container).
#   sudo ./install.sh             boot sync + supervisor gate + disable `hwclock -s`
#   sudo ./install.sh --bridge    also install the pc1 -> chrony refclock bridge
#   sudo ./install.sh --uninstall remove everything (rc.local / chrony.conf backups are left in place)
set -e
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
DIR="$(cd "$(dirname "$0")" && pwd)"
UNITS=/etc/systemd/system
DROPIN=$UNITS/supervisor.service.d/10-wait-time.conf
REFCLOCK='refclock SOCK /var/run/chrony.pc1.sock refid PC1 poll 2 precision 1e-4'

if [ "$1" = "--uninstall" ]; then
    systemctl disable --now pc1-time-bridge.service 2>/dev/null || true
    systemctl disable tmms-time-sync.service 2>/dev/null || true
    rm -f $UNITS/tmms-time-sync.service $UNITS/pc1-time-bridge.service $DROPIN \
          /usr/local/bin/tmms_time_sync.py /usr/local/bin/pc1_time_bridge.py
    if grep -qF "$REFCLOCK" /etc/chrony/chrony.conf; then
        sed -i "\#^$REFCLOCK\$#d" /etc/chrony/chrony.conf
        systemctl restart chrony
    fi
    systemctl daemon-reload
    echo "uninstalled"
    exit 0
fi

install -m 755 "$DIR/tmms_time_sync.py" /usr/local/bin/tmms_time_sync.py
install -m 644 "$DIR/tmms-time-sync.service" $UNITS/
install -d $UNITS/supervisor.service.d
install -m 644 "$DIR/supervisor-wait-time.conf" $DROPIN

# rtc0 has no working backup battery, so `hwclock -s` resets the clock to 1970 on every boot
if grep -qE '^[^#]*hwclock -s' /etc/rc.local 2>/dev/null; then
    cp -n /etc/rc.local /etc/rc.local.bak
    sed -i -E 's/^([^#]*hwclock -s.*)$/# \1  # disabled by tmms timesync/' /etc/rc.local
    echo "disabled 'hwclock -s' in /etc/rc.local (backup: /etc/rc.local.bak)"
fi

if [ "$1" = "--bridge" ]; then
    install -m 755 "$DIR/pc1_time_bridge.py" /usr/local/bin/pc1_time_bridge.py
    install -m 644 "$DIR/pc1-time-bridge.service" $UNITS/
    if ! grep -qF "$REFCLOCK" /etc/chrony/chrony.conf; then
        cp -n /etc/chrony/chrony.conf /etc/chrony/chrony.conf.pre-bridge
        echo "$REFCLOCK" >> /etc/chrony/chrony.conf
        echo "added refclock to /etc/chrony/chrony.conf (backup: chrony.conf.pre-bridge)"
    fi
fi

systemctl daemon-reload
systemctl enable tmms-time-sync.service
if [ "$1" = "--bridge" ]; then
    systemctl restart chrony
    systemctl enable --now pc1-time-bridge.service
fi
echo "installed. Takes effect on next boot; verify with: systemctl status tmms-time-sync"
