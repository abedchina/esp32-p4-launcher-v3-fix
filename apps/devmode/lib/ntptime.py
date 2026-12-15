# ntptime: the time from an NTP server.  ntptime.time() -> seconds since 1970 (UTC)
# The launcher already sets its clock by NTP when it is on Wi-Fi, so settime() only checks
# the server (time.localtime() is right without it).
import socket
import struct

host = "pool.ntp.org"
timeout = 2
NTP_DELTA = 2208988800                      # 1900 -> 1970


def time():
    q = bytearray(48)
    q[0] = 0x1B
    addr = socket.getaddrinfo(host, 123)[0][-1]
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.settimeout(timeout)
        s.sendto(q, addr)
        msg = s.recv(48)
    finally:
        s.close()
    return struct.unpack("!I", msg[40:44])[0] - NTP_DELTA


def settime():
    return time()
