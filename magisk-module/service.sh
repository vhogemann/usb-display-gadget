#!/system/bin/sh
# Boot-time launcher for dl165_ctl_srv (Magisk / KernelSU).
# Sleeps on loopback 127.0.0.1:5566 (0% idle CPU) and does NOT alter USB on boot.
MODDIR="${0%/*}"

# Wait until Android finishes booting before starting the control helper.
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 2
done

# Avoid starting a duplicate instance if another copy is already listening.
if pidof dl165_ctl_srv >/dev/null 2>&1; then
    exit 0
fi

nohup "${MODDIR}/bin/dl165_ctl_srv" \
    --script "${MODDIR}/bin/dl165_ctl.sh" \
    </dev/null >/data/local/tmp/dl165_ctl_srv.log 2>&1 &
