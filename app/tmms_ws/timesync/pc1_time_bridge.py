#!/usr/bin/env python3
"""Optional: feeds pc1's NTP time to chrony via refclock SOCK, ignoring pc1's unsynchronised flag.
See README.md (Option B)."""
import socket
import struct
import time

PC1 = ('192.168.123.161', 123)
CHRONY_SOCK = '/var/run/chrony.pc1.sock'
SOCK_MAGIC = 0x534f434b
NTP_EPOCH = 2208988800


def query(sock):
    t1 = time.time()
    sock.sendto(b'\x23' + 47 * b'\0', PC1)
    d, _ = sock.recvfrom(1024)
    t4 = time.time()
    f = struct.unpack('!12I', d[:48])
    t2 = f[8] - NTP_EPOCH + f[9] / 2**32
    t3 = f[10] - NTP_EPOCH + f[11] / 2**32
    return (t4 - t1) - (t3 - t2), t4, ((t2 - t1) + (t3 - t4)) / 2


def main():
    ntp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    ntp.settimeout(0.5)
    out = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    while True:
        try:
            _, local, offset = min(query(ntp) for _ in range(4))
            sec = int(local)
            # struct sock_sample: timeval, offset (ref - local), pulse, leap, pad, magic
            out.sendto(struct.pack('@qqdiiii', sec, int((local - sec) * 1e6), offset, 0, 0, 0, SOCK_MAGIC),
                       CHRONY_SOCK)
        except OSError:
            pass
        time.sleep(1)


if __name__ == '__main__':
    main()
