# Zone Guard, step 2: anything that comes into the zone = alarm.
# The first time, draw the zone on the board's screen with your finger (it is saved),
# or give it in numbers: p4.zone.watch("photo1", x, y, width, height)  (picture 640 x 480).
import p4, time

p4.zone.watch("photo1")
p4.zone.sensitivity(50)              # 0..100, higher = smaller things count

count = 0
while True:
    if p4.zone.entered():
        count += 1
        print("ALARM! something in the zone (%d times)" % count)
    if p4.zone.left():
        print("the zone is empty again")
    time.sleep(0.1)
