#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
from pathlib import Path
import runpy


if __name__ == "__main__":
    target = Path(__file__).resolve().with_name("build-private-code-arena-runtime.py")
    runpy.run_path(str(target), run_name="__main__")
