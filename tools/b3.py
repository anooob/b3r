#!/usr/bin/env python3
"""Entry point: python tools/b3.py <inspect|verify|extract|analyse> ..."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from b3tool.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
