# Code 2 - GUARD (run it every time; save it as main.py to run it without a PC)
#   a PERSON whose feet are in the dangerous place = ALARM
#   if the camera is not where it was for the photo, it does nothing (and says so on the screen)
import p4, time

p4.zone.guard()

while True:
    if p4.zone.entered():
        print("ALARM! a person in the dangerous place")
    if p4.zone.left():
        print("the place is empty again")
    time.sleep(0.1)
