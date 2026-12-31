#!/usr/bin/env python3
"""Create private, single-install seed files. Never copy a set to two cards."""
import argparse
import hashlib
import os
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("directory", type=Path, help="new private staging directory")
args = parser.parse_args()
os.umask(0o077)
args.directory.mkdir(mode=0o700)
record = b"MXRNGv1\0" + (1).to_bytes(8, "little") + os.urandom(48)
(args.directory / "A").write_bytes(record + hashlib.sha256(record).digest())
(args.directory / "B").write_bytes(bytes(96))
