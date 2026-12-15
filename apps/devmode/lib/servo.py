# Hobby servo (SG90, MG996R, ...) on PWM.
#   from servo import Servo
#   s = Servo(31)            # signal on GPIO31, servo power from 5V
#   s.angle(90)
# 360-degree (continuous) servos: s.speed(-100..100), 0 = stop.
from machine import Pin, PWM


class Servo:
    def __init__(self, pin, freq=50, min_us=500, max_us=2500, max_angle=180):
        self.pwm = PWM(pin if isinstance(pin, Pin) else Pin(pin), freq=freq)
        self.min_us = min_us
        self.max_us = max_us
        self.max_angle = max_angle
        self._angle = None

    def write_us(self, us):
        us = max(self.min_us, min(self.max_us, us))
        self.pwm.duty_ns(int(us * 1000))

    def angle(self, deg=None):
        if deg is None:
            return self._angle
        deg = max(0, min(self.max_angle, deg))
        self._angle = deg
        self.write_us(self.min_us + (self.max_us - self.min_us) * deg / self.max_angle)

    write_angle = angle

    def speed(self, pct):
        mid = (self.min_us + self.max_us) / 2
        pct = max(-100, min(100, pct))
        self.write_us(mid + (self.max_us - mid) * pct / 100)

    def off(self):
        self.pwm.duty_u16(0)

    def deinit(self):
        self.pwm.deinit()
