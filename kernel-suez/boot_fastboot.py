#!/usr/bin/env python3
"""
boot_fastboot.py — Trigger amonet Hacked Fastboot (or Recovery) on MT8173 suez.

Watches for the MediaTek MT8173 Preloader CDC-ACM port (USB 0e8d:2000,
/dev/ttyACM*) to appear during power-on/reboot, waits for its 'Y' ready byte,
and sends 'FACTFACT' (Hacked Fastboot) or 'FACTORYM' (TWRP Recovery).
"""

import glob
import os
import sys
import termios
import time


def find_preloader_tty():
    for dev_path in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        usb_dir = os.path.realpath(os.path.join(dev_path, "device", ".."))
        vid_file = os.path.join(usb_dir, "idVendor")
        pid_file = os.path.join(usb_dir, "idProduct")
        if os.path.exists(vid_file) and os.path.exists(pid_file):
            vid = open(vid_file).read().strip().lower()
            pid = open(pid_file).read().strip().lower()
            if vid == "0e8d" and pid == "2000":
                return "/dev/" + os.path.basename(dev_path)
    return None


def configure_raw_115200(fd):
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0  # iflag
    attrs[1] = 0  # oflag
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0  # lflag (raw)
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 10
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def main():
    cmd = sys.argv[1].encode("ascii") if len(sys.argv) > 1 else b"FACTFACT"
    print(f"Waiting for MT8173 Preloader (0e8d:2000) to send {cmd.decode()}...")
    print("Keep the tablet plugged in via USB (or power it off and plug it in).")

    while True:
        port = find_preloader_tty()
        if not port:
            time.sleep(0.05)
            continue

        print(f"Found preloader at {port} — opening...")
        try:
            fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
        except OSError as e:
            print(f"  retrying open ({e})...")
            time.sleep(0.05)
            continue

        try:
            configure_raw_115200(fd)
            # Wait for preloader 'Y' ready byte
            while True:
                b = os.read(fd, 1)
                if b == b"Y":
                    print(f"Preloader ready ('Y')! Sending {cmd.decode()}...")
                    os.write(fd, cmd)
                    time.sleep(0.2)
                    print("Done! The tablet should now enter HACKED FASTBOOT mode.")
                    return 0
                if not b:
                    break
        except OSError as e:
            print(f"  port closed ({e}), waiting for next boot cycle...")
        finally:
            try:
                os.close(fd)
            except OSError:
                pass
        time.sleep(0.2)


if __name__ == "__main__":
    sys.exit(main())
