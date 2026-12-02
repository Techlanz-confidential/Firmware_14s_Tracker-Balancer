"""python -m tools.bms_dashboard   or   python tools/bms_dashboard"""
import sys
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
    from bms_dashboard.app import main
else:
    from .app import main

main()
