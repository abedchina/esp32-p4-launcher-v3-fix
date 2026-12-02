#!/usr/bin/env python3
"""Sound Python - Developer Mode's MicroPython, listening from the start (p4.sound), with the sound screen.
    python apps/sound_python/build.py   -> build/apps/sound_python/sound_python.papp
The code is apps/devmode (built with -DDM_SOUND_APP); this folder has the name, version and icon."""
import os
import runpy

HERE = os.path.dirname(os.path.abspath(__file__))
os.environ["DM_VARIANT"] = "sound"
runpy.run_path(os.path.join(HERE, "..", "devmode", "build.py"), run_name="__main__")
