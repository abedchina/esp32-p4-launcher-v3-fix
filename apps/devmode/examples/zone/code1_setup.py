# Code 1 - SETUP (run it once, and again only if the camera moved or the place changed)
#   1. mark the dangerous place with your finger on the board's screen
#   2. the board counts 3, 2, 1 and takes ONE photo (the old one is deleted)
#   3. the photo + the place are saved on the card (/sd/zones)
import p4

p4.zone.setup()
