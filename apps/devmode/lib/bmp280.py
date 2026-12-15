# BMP280 (temperature, pressure) and BME280 (+ humidity), I2C 0x76 (0x77 with SDO high).
#   from machine import I2C
#   from bmp280 import BMP280
#   s = BMP280(I2C(0))
#   print(s.temperature, s.pressure, s.humidity, s.altitude())
# temperature in C, pressure in hPa, humidity in % (None on a BMP280).
import time


def _u16(b, i):
    return b[i] | b[i + 1] << 8


def _s16(b, i):
    v = _u16(b, i)
    return v - 65536 if v & 0x8000 else v


class BMP280:
    def __init__(self, i2c, addr=0x76):
        self.i2c = i2c
        self.addr = addr
        self.chip = i2c.readfrom_mem(addr, 0xD0, 1)[0]
        if self.chip not in (0x56, 0x57, 0x58, 0x60):
            raise OSError("not a BMP280/BME280 (id 0x%02x)" % self.chip)
        c = i2c.readfrom_mem(addr, 0x88, 24)
        self.T = (_u16(c, 0), _s16(c, 2), _s16(c, 4))
        self.P = (_u16(c, 6),) + tuple(_s16(c, i) for i in range(8, 24, 2))
        self.bme = self.chip == 0x60
        if self.bme:
            h1 = i2c.readfrom_mem(addr, 0xA1, 1)[0]
            h = i2c.readfrom_mem(addr, 0xE1, 7)
            h4 = (h[3] << 4) | (h[4] & 0x0F)
            h5 = (h[5] << 4) | (h[4] >> 4)
            self.H = (h1, _s16(h, 0), h[2],
                      h4 - 4096 if h4 & 0x800 else h4,
                      h5 - 4096 if h5 & 0x800 else h5,
                      h[6] - 256 if h[6] & 0x80 else h[6])
            i2c.writeto_mem(addr, 0xF2, b"\x01")    # humidity x1 (before ctrl_meas)
        i2c.writeto_mem(addr, 0xF5, b"\x00")        # no standby filter
        i2c.writeto_mem(addr, 0xF4, b"\x27")        # temp x1, pressure x1, normal mode
        time.sleep_ms(10)
        self._t_fine = 0.0

    def _raw(self):
        d = self.i2c.readfrom_mem(self.addr, 0xF7, 8)
        p = (d[0] << 12) | (d[1] << 4) | (d[2] >> 4)
        t = (d[3] << 12) | (d[4] << 4) | (d[5] >> 4)
        h = (d[6] << 8) | d[7]
        return t, p, h

    def read(self):
        """(temperature C, pressure hPa, humidity % or None)"""
        adc_t, adc_p, adc_h = self._raw()
        T1, T2, T3 = self.T
        v1 = (adc_t / 16384.0 - T1 / 1024.0) * T2
        v2 = (adc_t / 131072.0 - T1 / 8192.0) ** 2 * T3
        tf = v1 + v2
        temp = tf / 5120.0
        P1, P2, P3, P4, P5, P6, P7, P8, P9 = self.P
        v1 = tf / 2.0 - 64000.0
        v2 = v1 * v1 * P6 / 32768.0
        v2 = v2 + v1 * P5 * 2.0
        v2 = v2 / 4.0 + P4 * 65536.0
        v1 = (P3 * v1 * v1 / 524288.0 + P2 * v1) / 524288.0
        v1 = (1.0 + v1 / 32768.0) * P1
        if v1 == 0:
            press = 0.0
        else:
            p = 1048576.0 - adc_p
            p = (p - v2 / 4096.0) * 6250.0 / v1
            v1 = P9 * p * p / 2147483648.0
            v2 = p * P8 / 32768.0
            press = (p + (v1 + v2 + P7) / 16.0) / 100.0
        hum = None
        if self.bme:
            H1, H2, H3, H4, H5, H6 = self.H
            h = tf - 76800.0
            h = (adc_h - (H4 * 64.0 + H5 / 16384.0 * h)) * (
                H2 / 65536.0 * (1.0 + H6 / 67108864.0 * h * (1.0 + H3 / 67108864.0 * h)))
            h = h * (1.0 - H1 * h / 524288.0)
            hum = max(0.0, min(100.0, h))
        return temp, press, hum

    @property
    def temperature(self):
        return self.read()[0]

    @property
    def pressure(self):
        return self.read()[1]

    @property
    def humidity(self):
        return self.read()[2]

    def altitude(self, sea_level_hpa=1013.25):
        """meters, from the pressure"""
        return 44330.0 * (1.0 - (self.pressure / sea_level_hpa) ** 0.1903)


BME280 = BMP280
