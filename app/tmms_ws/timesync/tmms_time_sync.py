#!/usr/bin/env python3
"""Boot-time clock sync for pc5 from pc1, run once by tmms-time-sync.service. See README.md."""
import socket
import struct
import subprocess
import sys
import time

PC1 = ('192.168.123.161', 123)
NTP_EPOCH = 2208988800
PC1_WAIT_S = 90          # pc1 may still be booting
CHRONY_TRIES = 10        # x 3 s
STEP_THRESHOLD_S = 0.5
MAX_RTT_S = 0.05         # drop samples disturbed by a clock step or a slow reply


def log(msg):
    print(msg, flush=True)


def query(sock):
    t1 = time.time()
    sock.sendto(b'\x23' + 47 * b'\0', PC1)
    d, _ = sock.recvfrom(1024)
    t4 = time.time()
    f = struct.unpack('!12I', d[:48])
    t2 = f[8] - NTP_EPOCH + f[9] / 2**32
    t3 = f[10] - NTP_EPOCH + f[11] / 2**32
    return (t4 - t1) - (t3 - t2), ((t2 - t1) + (t3 - t4)) / 2, d[0] >> 6


def sample_pc1(sock, n=8):
    """Best-RTT (rtt, offset, leap) of n queries, or None if pc1 did not answer."""
    good = []
    for _ in range(n):
        try:
            r = query(sock)
            if 0 <= r[0] < MAX_RTT_S:
                good.append(r)
        except OSError:
            pass
        time.sleep(0.1)
    return min(good) if good else None


def chronyc(*args, timeout=10):
    try:
        return subprocess.run(['chronyc'] + list(args), stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=timeout).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def step_from_pc1(sock):
    best = sample_pc1(sock)
    if best is None:
        log('pc1 stopped answering, clock left as is')
        return
    offset = best[1]
    if abs(offset) < STEP_THRESHOLD_S:
        log('clock already within %.3f s of pc1' % offset)
        return
    time.clock_settime(time.CLOCK_REALTIME, time.time() + offset)
    log('stepped clock by %+.3f s to pc1 time' % offset)


def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(1.0)

    deadline = time.monotonic() + PC1_WAIT_S
    best = None
    while best is None and time.monotonic() < deadline:
        best = sample_pc1(sock, 3)
        if best is None:
            time.sleep(2)
    if best is None:
        log('pc1 NTP not reachable after %d s, clock left as is' % PC1_WAIT_S)
        return

    _, offset, leap = best
    log('pc1 reachable: leap=%d, offset %+.3f s' % (leap, offset))

    if leap != 3:
        # pc1 is synchronised, so chrony accepts it and steps the clock itself
        if chronyc('waitsync', str(CHRONY_TRIES), '0.1', '0', '3', timeout=CHRONY_TRIES * 3 + 10):
            log('chrony synced to pc1')
            return
        log('chrony did not converge, forcing a step')
        chronyc('makestep')
        time.sleep(2)
        best = sample_pc1(sock)
        if best and abs(best[1]) < STEP_THRESHOLD_S:
            log('chrony stepped to pc1')
            return
    else:
        log('pc1 reports unsynchronised (no internet / no "local stratum"), chrony will reject it')

    step_from_pc1(sock)


if __name__ == '__main__':
    try:
        main()
    except Exception as e:  # never block boot
        log('time sync failed: %s' % e)
    sys.exit(0)
