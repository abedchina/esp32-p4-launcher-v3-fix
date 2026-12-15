# Character LCD 16x2 / 20x4 with the I2C backpack (PCF8574, address 0x27 or 0x3F).
#   from machine import I2C
#   from lcd_i2c import LCD
#   lcd = LCD(I2C(0))                    # LCD(I2C(0), 0x3F, rows=4, cols=20) for a 20x4
#   lcd.move(0, 0); lcd.text("Hello")    # column, row
# Also the common I2cLcd API: I2cLcd(i2c, addr, rows, cols) with move_to, putstr, clear,
# backlight_on/off, show_cursor/hide_cursor, blink_cursor_on/off, custom_char.
# Backpack bits: P0=RS P1=RW P2=E P3=backlight P4-P7=D4-D7
import time

_ROW = (0x00, 0x40, 0x14, 0x54)


class LCD:
    def __init__(self, i2c, addr=0x27, rows=2, cols=16):
        self.i2c = i2c
        self.addr = addr
        self.rows = rows
        self.cols = cols
        self.bl = 0x08
        self.ctrl = 0x0C                    # display on, no cursor
        self.col = self.row = 0
        time.sleep_ms(50)
        for _ in range(3):
            self._nibble(0x30)
            time.sleep_ms(5)
        self._nibble(0x20)                  # 4-bit mode
        self.cmd(0x28)                      # 2+ lines, 5x8
        self.cmd(self.ctrl)
        self.cmd(0x06)                      # move right
        self.clear()

    def _out(self, b):
        self.i2c.writeto(self.addr, bytes([b | self.bl]))

    def _nibble(self, b):
        self._out(b | 0x04)                 # E high
        self._out(b & ~0x04)                # E low

    def _send(self, value, rs):
        self._nibble((value & 0xF0) | rs)
        self._nibble(((value << 4) & 0xF0) | rs)

    def cmd(self, c):
        self._send(c, 0)
        if c <= 3:
            time.sleep_ms(2)

    def clear(self):
        self.cmd(0x01)
        self.col = self.row = 0

    def home(self):
        self.cmd(0x02)
        self.col = self.row = 0

    def move(self, col, row):
        self.col, self.row = col, row
        self.cmd(0x80 | (col + _ROW[row % 4]))

    def text(self, s):
        for ch in str(s):
            if ch == "\n" or self.col >= self.cols:
                self.move(0, (self.row + 1) % self.rows)
                if ch == "\n":
                    continue
            self._send(ord(ch) & 0xFF, 1)
            self.col += 1

    def backlight(self, on=True):
        self.bl = 0x08 if on else 0
        self._out(0)

    def display(self, on=True):
        self.ctrl = (self.ctrl | 0x04) if on else (self.ctrl & ~0x04)
        self.cmd(self.ctrl)

    def cursor(self, on=True, blink=False):
        self.ctrl = (self.ctrl & ~0x03) | (0x02 if on else 0) | (0x01 if blink else 0)
        self.cmd(self.ctrl)

    def custom_char(self, location, charmap):
        """location 0..7, charmap: 8 bytes (5 bits each). Show it with text(chr(location))."""
        self.cmd(0x40 | ((location & 7) << 3))
        for b in charmap[:8]:
            self._send(b, 1)
        self.move(self.col, self.row)

    # the common I2cLcd / LcdApi names
    move_to = move
    putstr = text

    def putchar(self, ch):
        self.text(ch)

    def backlight_on(self):
        self.backlight(True)

    def backlight_off(self):
        self.backlight(False)

    def display_on(self):
        self.display(True)

    def display_off(self):
        self.display(False)

    def show_cursor(self):
        self.cursor(True)

    def hide_cursor(self):
        self.cursor(False)

    def blink_cursor_on(self):
        self.cursor(True, True)

    def blink_cursor_off(self):
        self.cursor(True, False)


class I2cLcd(LCD):
    def __init__(self, i2c, i2c_addr=0x27, num_lines=2, num_columns=16):
        super().__init__(i2c, i2c_addr, num_lines, num_columns)
