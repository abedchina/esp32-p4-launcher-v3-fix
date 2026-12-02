# Zone Guard - anything that comes into the dangerous place = ALARM.
#   1. the board asks: mark the dangerous place with your finger on its screen
#   2. it counts 3, 2, 1 (take your hand out) and takes ONE photo of the place (the old one goes)
#   3. it guards: something comes in -> ALARM here and a red blinking rectangle
import p4, time

p4.zone.setup()          # one photo only: the old one is replaced

while True:
    if p4.zone.entered():
        print("ALARM! something in the dangerous place")
    if p4.zone.left():
        print("empty again")
    time.sleep(0.1)
