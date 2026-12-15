# Stepper motors.
# 28BYJ-48 + ULN2003 board (4 wires IN1..IN4):
#   from stepper import Stepper
#   m = Stepper(28, 29, 30, 31)
#   m.angle(90); m.step(-512)
# STEP/DIR drivers (A4988, DRV8825, TMC2208):
#   from stepper import StepDir
#   m = StepDir(step=32, dir=33, steps_per_rev=200)
#   m.step(400, speed_hz=800)
from machine import Pin
import time

_HALF = ((1, 0, 0, 0), (1, 1, 0, 0), (0, 1, 0, 0), (0, 1, 1, 0),
         (0, 0, 1, 0), (0, 0, 1, 1), (0, 0, 0, 1), (1, 0, 0, 1))
_FULL = ((1, 1, 0, 0), (0, 1, 1, 0), (0, 0, 1, 1), (1, 0, 0, 1))


def _pin(p):
    return p if isinstance(p, Pin) else Pin(p)


class Stepper:
    def __init__(self, in1, in2, in3, in4, delay_ms=2, half_step=True, steps_per_rev=None):
        self.pins = [_pin(p) for p in (in1, in2, in3, in4)]
        for p in self.pins:
            p.init(Pin.OUT, value=0)
        self.seq = _HALF if half_step else _FULL
        self.delay_ms = delay_ms
        self.steps_per_rev = steps_per_rev or (4096 if half_step else 2048)   # 28BYJ-48
        self.i = 0
        self.position = 0

    def step(self, n):
        d = 1 if n > 0 else -1
        for _ in range(abs(n)):
            self.i = (self.i + d) % len(self.seq)
            for p, v in zip(self.pins, self.seq[self.i]):
                p.value(v)
            self.position += d
            time.sleep_ms(self.delay_ms)

    def angle(self, deg):
        self.step(round(deg * self.steps_per_rev / 360))

    def off(self):
        for p in self.pins:
            p.value(0)


class StepDir:
    def __init__(self, step, dir, enable=None, steps_per_rev=200):
        self.step_pin = _pin(step)
        self.dir_pin = _pin(dir)
        self.step_pin.init(Pin.OUT, value=0)
        self.dir_pin.init(Pin.OUT, value=0)
        self.en = None
        if enable is not None:
            self.en = _pin(enable)
            self.en.init(Pin.OUT, value=0)  # low = driver on
        self.steps_per_rev = steps_per_rev
        self.position = 0

    def step(self, n, speed_hz=500):
        self.dir_pin.value(1 if n > 0 else 0)
        half = max(1, 500000 // speed_hz)
        for _ in range(abs(n)):
            self.step_pin.value(1)
            time.sleep_us(half)
            self.step_pin.value(0)
            time.sleep_us(half)
        self.position += n

    def angle(self, deg, speed_hz=500):
        self.step(round(deg * self.steps_per_rev / 360), speed_hz)

    def enable(self, on=True):
        if self.en:
            self.en.value(0 if on else 1)
