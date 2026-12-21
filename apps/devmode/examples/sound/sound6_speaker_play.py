# p4.speaker: your own recordings and tones on the board's speaker (Developer Mode 1.13+)
#
# 1. Record on a phone, e.g. "Pull over for a coffee, you look tired".
# 2. Upload it with the SD tool to /sd/sounds (it turns m4a / mp3 into WAV by itself),
#    named in English: coffee.m4a -> /sd/sounds/coffee.wav
# 3. Run this file.
import p4
import time

p4.speaker.volume(80)                       # 0..100

p4.speaker.beep()                           # a short beep
time.sleep(0.5)
for f in (523, 659, 784, 1047):             # do mi sol do
    p4.speaker.tone(f, 150, wait=True)

try:
    secs = p4.speaker.play("/sd/sounds/coffee.wav")   # starts and returns at once
    print("playing %.1f s" % secs)
    while p4.speaker.playing():             # the program keeps running meanwhile
        print(".", end="")
        time.sleep(0.2)
    print(" done")
except OSError as e:
    print("upload /sd/sounds/coffee.wav first:", e)
