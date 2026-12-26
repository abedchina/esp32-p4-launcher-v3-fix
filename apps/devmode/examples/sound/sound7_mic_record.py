# p4.mic: record your voice to the SD card and play it back (Developer Mode 1.14+)
#
# Speak after the beep. The recording ends 1.5 s after you stop talking (or after 8 s),
# then the board plays it back on its speaker. The file stays in /sd/sounds/my_voice.wav.
import os
import p4
import time

try:
    os.mkdir("/sd/sounds")                  # the folder for recordings (already there: fine)
except OSError:
    pass

p4.mic.gain(30)                             # 0..42 dB: louder if the level stays low
p4.speaker.volume(80)

p4.speaker.tone(880, 150, wait=True)        # the beep: speak now
print("recording... speak")
p4.mic.record("/sd/sounds/my_voice.wav", 8, silence=1.5, wait=False)
while p4.mic.recording():                   # a level bar while you talk
    print("#" * (p4.mic.level() // 4))
    time.sleep(0.1)
secs = p4.mic.wait()
print("recorded %.1f s - playing it back" % secs)

p4.speaker.play("/sd/sounds/my_voice.wav", wait=True)
print("done")
