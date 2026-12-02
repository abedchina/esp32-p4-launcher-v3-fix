#!/usr/bin/env python3
"""Sound AI - the microphone + a sound model (YAMNet) says what it hears, in Hebrew and English (launcher 0.34+).
    python apps/sound_ai/build.py   -> build/apps/sound_ai/sound_ai.papp
Data: sound_tab.h from C:/ecm/ai/yamnet/gen_app_data.py, font_he.h from gen_font.py."""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "papp-sdk", "tools"))
import papp_build  # noqa: E402

papp_build.build("sound_ai", [os.path.join(HERE, "main.c")], libc=True)
