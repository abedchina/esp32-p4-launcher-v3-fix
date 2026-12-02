#!/usr/bin/env python3
"""Megaphone - the board's microphone live on the speaker (launcher 0.34+, AUDI v2 mic).
    python apps/megaphone/build.py   -> build/apps/megaphone/megaphone.papp"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "papp-sdk", "tools"))
import papp_build  # noqa: E402

papp_build.build("megaphone", [os.path.join(HERE, "main.c")], libc=True)
