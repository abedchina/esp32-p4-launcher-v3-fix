#!/usr/bin/env python3
"""Tilt Space - an MPU-6050 flies a 3D ship through space. By Abed Mihilia.
    python apps/tilt_space/build.py   -> build/apps/tilt_space/tilt_space.papp"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "papp-sdk", "tools"))
import papp_build  # noqa: E402

papp_build.build("tilt_space", [os.path.join(HERE, "main.c")], libc=True)
