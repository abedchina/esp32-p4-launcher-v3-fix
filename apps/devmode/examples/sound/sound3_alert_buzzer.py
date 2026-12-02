# 3 - any alert sound (siren, glass, dog, knock, alarm, baby...) -> buzzer on GPIO 28
import p4, time
from machine import Pin, PWM

buzzer = PWM(Pin(28), freq=2000, duty_u16=0)
p4.sound.load()
while True:
    if p4.sound.new():
        a = p4.sound.alert()
        if a:
            en, he, p = a
            print("התראה:", he, "/", en, int(p * 100), "%")
            buzzer.duty_u16(32768)
        else:
            buzzer.duty_u16(0)
    time.sleep(0.05)
