# SH1106 OLED (the common 1.3" 128x64, I2C) - like ssd1306 but page by page.
#   import sh1106
#   oled = sh1106.SH1106_I2C(128, 64, I2C(0))        # address 0x3C
#   oled.text("Hello", 0, 0); oled.show()
import framebuf


class SH1106_I2C(framebuf.FrameBuffer):
    def __init__(self, width, height, i2c, addr=0x3C, rotate=0):
        self.width = width
        self.height = height
        self.i2c = i2c
        self.addr = addr
        self.pages = height // 8
        self.buffer = bytearray(self.pages * width)
        self.temp = bytearray(2)
        super().__init__(self.buffer, width, height, framebuf.MONO_VLSB)
        for cmd in (0xAE, 0xD5, 0x80, 0xA8, height - 1, 0xD3, 0x00, 0x40, 0xAD, 0x8B,
                    0xA1 if not rotate else 0xA0, 0xC8 if not rotate else 0xC0,
                    0xDA, 0x12, 0x81, 0x80, 0xD9, 0x22, 0xDB, 0x35, 0xA4, 0xA6, 0xAF):
            self.write_cmd(cmd)
        self.fill(0)
        self.show()

    def write_cmd(self, cmd):
        self.temp[0] = 0x80
        self.temp[1] = cmd
        self.i2c.writeto(self.addr, self.temp)

    def show(self):
        w = self.width
        mv = memoryview(self.buffer)
        for page in range(self.pages):
            self.write_cmd(0xB0 | page)
            self.write_cmd(0x02)            # the SH1106 has 132 columns: the panel starts at 2
            self.write_cmd(0x10)
            self.i2c.writevto(self.addr, [b"\x40", mv[page * w:(page + 1) * w]])

    def poweroff(self):
        self.write_cmd(0xAE)

    def poweron(self):
        self.write_cmd(0xAF)

    def contrast(self, c):
        self.write_cmd(0x81)
        self.write_cmd(c)

    def invert(self, invert):
        self.write_cmd(0xA7 if invert else 0xA6)
