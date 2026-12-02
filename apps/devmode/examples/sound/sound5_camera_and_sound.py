# 5 - camera AI + sound AI together: eyes closed or baby crying -> LED 33
import p4, time
from machine import Pin

led = Pin(33, Pin.OUT)
p4.ai.load("eyes")                  # camera model (the picture shows a sound line on top)
p4.sound.load()
while True:
    sleepy = p4.ai.seen("closed", 3)
    crying = p4.sound.heard("Baby cry", 0.35)
    led.value(1 if (sleepy or crying) else 0)
    time.sleep(0.1)
