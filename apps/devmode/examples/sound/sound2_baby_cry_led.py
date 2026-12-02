# 2 - baby crying -> LED on GPIO 33
import p4, time
from machine import Pin

led = Pin(33, Pin.OUT)
p4.sound.load("yamnet", 2)          # decide every 2 seconds
while True:
    if p4.sound.new():
        if p4.sound.heard("Baby cry", 0.35):     # also p4.sound.heard("בכי תינוק")
            print("בכי תינוק! Baby crying!")
            led.value(1)
        else:
            led.value(0)
    time.sleep(0.05)
