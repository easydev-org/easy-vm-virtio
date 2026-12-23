#!/usr/bin/env python3
import os, sys, pathlib
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "linux-initramfs"))
from vsock_bsd_il_test import run_os
sys.exit(0 if run_os("dragonfly") else 1)
