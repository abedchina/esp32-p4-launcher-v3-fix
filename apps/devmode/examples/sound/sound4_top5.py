# 4 - the 5 strongest sounds + the microphone level
import p4, time

p4.sound.load("yamnet", 1)          # every second
while True:
    if p4.sound.new():
        print("--- level", p4.sound.level())
        for en, he, p in p4.sound.result(5):
            print("%3d%%  %s  %s" % (int(p * 100), he, en))
    time.sleep(0.05)
