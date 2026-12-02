# 1 - what do I hear? (Hebrew + English, a decision every 2 seconds)
import p4, time

p4.sound.load()                     # microphone + YAMNet (521 sounds)
while True:
    if p4.sound.new():              # a new decision
        top = p4.sound.top()
        if top:
            en, he, p = top
            print(he, "|", en, int(p * 100), "%")
        else:
            print("quiet / שקט")
    time.sleep(0.05)
