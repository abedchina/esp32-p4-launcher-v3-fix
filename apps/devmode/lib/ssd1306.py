# SSD1306 OLED (128x64 / 128x32, I2C) - same API as MicroPython's ssd1306.
#   from machine import I2C
#   import ssd1306
#   oled = ssd1306.SSD1306_I2C(128, 64, I2C(0))      # address 0x3C (0x3D with the jumper)
#   oled.text("Hello", 0, 0); oled.show()
# Drawing (FrameBuffer): fill, pixel, text, line, hline, vline, rect, fill_rect, ellipse, blit, scroll.
from micropython import const
import framebuf

_CONTRAST = const(0x81)
_ENTIRE_ON = const(0xA4)
_NORM_INV = const(0xA6)
_DISP = const(0xAE)
_MEM_ADDR = const(0x20)
_COL_ADDR = const(0x21)
_PAGE_ADDR = const(0x22)
_START_LINE = const(0x40)
_SEG_REMAP = const(0xA0)
_MUX_RATIO = const(0xA8)
_IREF = const(0xAD)
_COM_DIR = const(0xC0)
_DISP_OFFSET = const(0xD3)
_COM_PIN_CFG = const(0xDA)
_CLK_DIV = const(0xD5)
_PRECHARGE = const(0xD9)
_VCOM_DESEL = const(0xDB)
_CHARGE_PUMP = const(0x8D)


class SSD1306(framebuf.FrameBuffer):
    def __init__(self, width, height, external_vcc):
        self.width = width
        self.height = height
        self.external_vcc = external_vcc
        self.pages = height // 8
        self.buffer = bytearray(self.pages * width)
        super().__init__(self.buffer, width, height, framebuf.MONO_VLSB)
        self.init_display()

    def init_display(self):
        for cmd in (
            _DISP,
            _MEM_ADDR, 0x00,
            _START_LINE | 0x00,
            _SEG_REMAP | 0x01,
            _MUX_RATIO, self.height - 1,
            _COM_DIR | 0x08,
            _DISP_OFFSET, 0x00,
            _COM_PIN_CFG, 0x02 if self.width > 2 * self.height else 0x12,
            _CLK_DIV, 0x80,
            _PRECHARGE, 0x22 if self.external_vcc else 0xF1,
            _VCOM_DESEL, 0x30,
            _CONTRAST, 0xFF,
            _ENTIRE_ON,
            _NORM_INV,
            _IREF, 0x30,
            _CHARGE_PUMP, 0x10 if self.external_vcc else 0x14,
            _DISP | 0x01,
        ):
            self.write_cmd(cmd)
        self.fill(0)
        self.show()

    def poweroff(self):
        self.write_cmd(_DISP | 0x00)

    def poweron(self):
        self.write_cmd(_DISP | 0x01)

    def contrast(self, contrast):
        self.write_cmd(_CONTRAST)
        self.write_cmd(contrast)

    def invert(self, invert):
        self.write_cmd(_NORM_INV | (invert & 1))

    def rotate(self, rotate):
        self.write_cmd(_COM_DIR | ((rotate & 1) << 3))
        self.write_cmd(_SEG_REMAP | (rotate & 1))

    def show(self):
        x0 = 0
        x1 = self.width - 1
        if self.width != 128:               # narrow panels sit in the middle of the 128 columns
            off = (128 - self.width) // 2
            x0 += off
            x1 += off
        self.write_cmd(_COL_ADDR)
        self.write_cmd(x0)
        self.write_cmd(x1)
        self.write_cmd(_PAGE_ADDR)
        self.write_cmd(0)
        self.write_cmd(self.pages - 1)
        self.write_data(self.buffer)


class SSD1306_I2C(SSD1306):
    def __init__(self, width, height, i2c, addr=0x3C, external_vcc=False):
        self.i2c = i2c
        self.addr = addr
        self.temp = bytearray(2)
        self.write_list = [b"\x40", None]
        super().__init__(width, height, external_vcc)

    def write_cmd(self, cmd):
        self.temp[0] = 0x80
        self.temp[1] = cmd
        self.i2c.writeto(self.addr, self.temp)

    def write_data(self, buf):
        self.write_list[1] = buf
        self.i2c.writevto(self.addr, self.write_list)


class SSD1306_SPI(SSD1306):
    def __init__(self, width, height, spi, dc, res, cs, external_vcc=False):
        self.rate = 10 * 1024 * 1024
        dc.init(dc.OUT, value=0)
        res.init(res.OUT, value=0)
        cs.init(cs.OUT, value=1)
        self.spi = spi
        self.dc = dc
        self.res = res
        self.cs = cs
        import time
        self.res(1)
        time.sleep_ms(1)
        self.res(0)
        time.sleep_ms(10)
        self.res(1)
        super().__init__(width, height, external_vcc)

    def write_cmd(self, cmd):
        self.cs(1)
        self.dc(0)
        self.cs(0)
        self.spi.write(bytearray([cmd]))
        self.cs(1)

    def write_data(self, buf):
        self.cs(1)
        self.dc(1)
        self.cs(0)
        self.spi.write(buf)
        self.cs(1)
