# gamepad.py - a USB gamepad / joystick on the board's USB port (Developer Mode 1.12+)
#
#   from gamepad import Gamepad
#   pad = Gamepad()            # player 0 (the first pad plugged in)
#   while True:
#       pad.update()           # read the pad once per loop
#       if pad.pressed("A"):   # held now
#       if pad.clicked("A"):   # True ONCE per press
#       pad.x, pad.y           # left stick  -100..100 (right / down = +)
#       pad.rx, pad.ry         # right stick -100..100
#       pad.lt, pad.rt         # triggers 0..100
#
# Button names: A B X Y L1 R1 L2 R2 SELECT START L3 R3 UP DOWN LEFT RIGHT
# (Xbox names: A = bottom button. On a PlayStation pad A = X-cross, B = circle,
#  X = square, Y = triangle.)
# HOME, or holding SELECT + START for 1 s, closes Developer Mode (the launcher's).
import p4

_G = p4.gamepad
BUTTONS = {
    "A": _G.BTN_A, "B": _G.BTN_B, "X": _G.BTN_X, "Y": _G.BTN_Y,
    "L1": _G.BTN_L1, "R1": _G.BTN_R1, "L2": _G.BTN_L2, "R2": _G.BTN_R2,
    "SELECT": _G.BTN_SELECT, "START": _G.BTN_START, "L3": _G.BTN_L3, "R3": _G.BTN_R3,
    "UP": _G.BTN_UP, "DOWN": _G.BTN_DOWN, "LEFT": _G.BTN_LEFT, "RIGHT": _G.BTN_RIGHT,
}


def _stick(v, dead):
    v = v * 100 // 32767
    if v > 100:
        v = 100
    if v < -100:
        v = -100
    return 0 if -dead < v < dead else v


class Gamepad:
    def __init__(self, player=0, deadzone=10):
        self.player = player
        self.deadzone = deadzone        # stick values closer to 0 than this count as 0
        self.connected = False
        self.buttons = 0
        self._before = 0
        self.x = self.y = self.rx = self.ry = 0
        self.lt = self.rt = 0

    def update(self):
        """Read the pad. Call once each time round the loop. False if no pad."""
        s = _G.read(self.player)
        self._before = self.buttons
        if s is None:
            self.connected = False
            self.buttons = 0
            self.x = self.y = self.rx = self.ry = self.lt = self.rt = 0
            return False
        self.connected = True
        self.buttons, lx, ly, rx, ry, lt, rt = s
        d = self.deadzone
        self.x, self.y = _stick(lx, d), _stick(ly, d)
        self.rx, self.ry = _stick(rx, d), _stick(ry, d)
        self.lt, self.rt = lt * 100 // 65535, rt * 100 // 65535
        return True

    def _bit(self, name):
        try:
            return BUTTONS[name.upper()]
        except KeyError:
            raise ValueError("no button %r; use one of %s" % (name, " ".join(BUTTONS)))

    def pressed(self, name):
        """True while the button is held."""
        return bool(self.buttons & self._bit(name))

    def clicked(self, name):
        """True once, in the update() where the button went down."""
        b = self._bit(name)
        return bool(self.buttons & b) and not (self._before & b)

    def released(self, name):
        """True once, in the update() where the button came up."""
        b = self._bit(name)
        return not (self.buttons & b) and bool(self._before & b)

    def held(self):
        """Names of all buttons held now, e.g. ['A', 'UP']."""
        return [n for n, b in BUTTONS.items() if self.buttons & b]

    def name(self):
        return _G.name(self.player)

    def __repr__(self):
        if not self.connected:
            return "<Gamepad %d: not connected>" % self.player
        return "<Gamepad %d x=%d y=%d rx=%d ry=%d lt=%d rt=%d %s>" % (
            self.player, self.x, self.y, self.rx, self.ry, self.lt, self.rt, " ".join(self.held()))
