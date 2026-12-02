#!/usr/bin/env python3
"""Mini Browser - a light web browser (no JavaScript): text, links, JPEG, Hebrew RTL, search.
    python apps/mini_browser/build.py   -> build/apps/mini_browser/mini_browser.papp
Font: gen_font.py -> font_he.h. JPEG: TJpgDec shared with apps/hand_robot."""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
HR = os.path.join(HERE, "..", "hand_robot")
sys.path.insert(0, os.path.join(HERE, "..", "..", "papp-sdk", "tools"))
import papp_build  # noqa: E402

papp_build.build("mini_browser", [os.path.join(HERE, "main.c"), os.path.join(HR, "tjpgd.c")],
                 includes=[HERE, HR], libc=True)
