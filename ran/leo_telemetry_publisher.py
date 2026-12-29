#!/usr/bin/env python3
"""Wrapper fino para `orbital_hypatia_ns3/leo_telemetry_publisher.py` (compatibilidade Marco 7)."""

from pathlib import Path
import runpy
import sys

_TARGET = Path(__file__).resolve().parent.parent / "orbital_hypatia_ns3" / "leo_telemetry_publisher.py"
if str(_TARGET.parent) not in sys.path:
    sys.path.insert(0, str(_TARGET.parent))
if __name__ == "__main__":
    runpy.run_path(str(_TARGET), run_name="__main__")
