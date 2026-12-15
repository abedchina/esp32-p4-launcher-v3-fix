# IR remote control, NEC protocol (most cheap remotes and receivers, 38 kHz).
# Receive (VS1838B / TSOP / KY-022: OUT -> GPIO, VCC 3.3V, GND):
#   from ir_nec import NEC_RX
#   ir = NEC_RX(30)
#   while True:
#       key = ir.read()                 # (address, command), "repeat" or None
#       if key: print(key)
# Send (IR LED through a transistor, or directly with 100R for a short range):
#   from ir_nec import NEC_TX
#   tx = NEC_TX(31)
#   tx.send(0x00, 0x45)
# The launcher records and sends the pulses with the RMT hardware (launcher 0.36+).
import esp32

REPEAT = "repeat"


def _near(v, target, tol=0.3):
    return abs(v - target) <= target * tol


def decode(level, us):
    """(level, durations) from esp32.pulses_in -> (address, command), REPEAT or None."""
    if level == 1 and us:                   # started at the idle level: drop it
        us = us[1:]
    if len(us) >= 3 and _near(us[0], 9000) and _near(us[1], 2250):
        return REPEAT
    if len(us) < 67 or not _near(us[0], 9000, 0.25) or not _near(us[1], 4500, 0.25):
        return None
    bits = 0
    for i in range(32):
        mark, space = us[2 + 2 * i], us[3 + 2 * i]
        if not _near(mark, 560, 0.5):
            return None
        if space > 1200:
            bits |= 1 << i
    addr = bits & 0xFF
    naddr = (bits >> 8) & 0xFF
    cmd = (bits >> 16) & 0xFF
    ncmd = (bits >> 24) & 0xFF
    if cmd ^ ncmd != 0xFF:
        return None
    if addr ^ naddr != 0xFF:                # extended NEC: 16-bit address
        addr = bits & 0xFFFF
    return addr, cmd


class NEC_RX:
    def __init__(self, pin):
        self.pin = pin

    def read(self, timeout_ms=1000):
        r = esp32.pulses_in(self.pin, 200, 12000, timeout_ms)
        if r is None:
            return None
        return decode(r[0], r[1])

    def raw(self, timeout_ms=5000):
        """Any remote (not only NEC): the pulses in us, to copy and send back with send_raw."""
        r = esp32.pulses_in(self.pin, 512, 15000, timeout_ms)
        return None if r is None else r[1]


class NEC_TX:
    def __init__(self, pin, freq=38000, duty=33):
        self.rmt = esp32.RMT(0, pin=pin, clock_div=80, tx_carrier=(freq, duty, 1))   # 1 tick = 1 us

    def send(self, addr, cmd):
        if addr > 0xFF:
            a = addr & 0xFFFF
        else:
            a = (addr & 0xFF) | ((~addr & 0xFF) << 8)
        bits = a | ((cmd & 0xFF) << 16) | ((~cmd & 0xFF) << 24)
        p = [9000, 4500]
        for i in range(32):
            p.append(560)
            p.append(1690 if bits >> i & 1 else 560)
        p.append(560)
        self.rmt.write_pulses(p, 1)

    def repeat(self):
        self.rmt.write_pulses([9000, 2250, 560], 1)

    def send_raw(self, us):
        """Durations from NEC_RX.raw(): marks and spaces, starting with a mark."""
        self.rmt.write_pulses(list(us), 1)
