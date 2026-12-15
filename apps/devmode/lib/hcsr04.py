# HC-SR04 ultrasonic distance sensor.
#   from hcsr04 import HCSR04
#   sensor = HCSR04(trigger_pin=34, echo_pin=35)
#   print(sensor.distance_cm())
# ECHO is 5 V: connect it through a divider (1k from ECHO, 2k to GND).
from machine import Pin, time_pulse_us
import time


class HCSR04:
    def __init__(self, trigger_pin, echo_pin, echo_timeout_us=30000):
        self.timeout = echo_timeout_us
        self.trigger = trigger_pin if isinstance(trigger_pin, Pin) else Pin(trigger_pin)
        self.echo = echo_pin if isinstance(echo_pin, Pin) else Pin(echo_pin)
        self.trigger.init(Pin.OUT, value=0)
        self.echo.init(Pin.IN)

    def _pulse(self):
        self.trigger.value(0)
        time.sleep_us(5)
        self.trigger.value(1)
        time.sleep_us(10)
        self.trigger.value(0)
        t = time_pulse_us(self.echo, 1, self.timeout)
        if t < 0:
            raise OSError(110, "out of range")      # ETIMEDOUT: no echo
        return t

    def distance_mm(self):
        return self._pulse() * 100 // 582

    def distance_cm(self):
        return self._pulse() / 58.2
