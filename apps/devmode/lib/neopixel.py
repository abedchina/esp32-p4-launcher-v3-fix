# NeoPixel / WS2812 driver (same API as MicroPython's neopixel).
# The launcher sends the bits with the RMT peripheral (machine.bitstream), so timing is exact.
from machine import bitstream


class NeoPixel:
    # G R B W order inside the strip
    ORDER = (1, 0, 2, 3)

    def __init__(self, pin, n, bpp=3, timing=1):
        self.pin = pin
        self.n = n
        self.bpp = bpp
        self.buf = bytearray(n * bpp)
        if hasattr(pin, "init"):
            pin.init(pin.OUT)
        # (high0, low0, high1, low1) in ns; timing=1 -> 800 kHz, 0 -> 400 kHz, or a 4-tuple
        self.timing = (
            ((400, 850, 800, 450) if timing else (800, 1700, 1600, 900))
            if isinstance(timing, int)
            else timing
        )

    def __len__(self):
        return self.n

    def __setitem__(self, i, v):
        offset = i * self.bpp
        for i in range(self.bpp):
            self.buf[offset + self.ORDER[i]] = v[i]

    def __getitem__(self, i):
        offset = i * self.bpp
        return tuple(self.buf[offset + self.ORDER[i]] for i in range(self.bpp))

    def fill(self, v):
        b = self.buf
        l = len(self.buf)
        bpp = self.bpp
        for i in range(bpp):
            c = v[i]
            j = self.ORDER[i]
            while j < l:
                b[j] = c
                j += bpp

    def write(self):
        bitstream(self.pin, 0, self.timing, self.buf)
