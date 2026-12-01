"""Copy the project API key to a newly mounted TF card over physical USB."""
import argparse
import sys
import time
from pathlib import Path

import serial


def wait_for(port, markers, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        line = port.readline()
        for marker in markers:
            if marker in line:
                return marker
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("--file", type=Path,
                        default=Path(__file__).resolve().parents[1] / "api_key.txt")
    args = parser.parse_args()
    raw = args.file.read_bytes()
    encoding = "utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    key = raw.decode(encoding).strip()
    if not (8 <= len(key) < 256 and all(33 <= ord(c) <= 126 for c in key)):
        sys.exit("Expected a single ASCII key in the input file.")
    port = serial.Serial(port=None, baudrate=115200, timeout=0.35, write_timeout=3)
    port.dtr = False
    port.rts = False
    port.port = args.port
    with port:
        port.reset_input_buffer()
        for _ in range(5):
            port.write(b"\nDSKEY?\n")
            state = wait_for(port, [b"DSKEY READY", b"DSKEY EXISTS"], 1.2)
            if state is not None:
                break
        if state != b"DSKEY READY":
            sys.exit("Board did not request a key. Check firmware, TF card or existing file.")
        port.write(b"DSKEY!" + key.encode("ascii") + b"\n")
        if wait_for(port, [b"DSKEY SAVED", b"DSKEY FAILED"], 5) != b"DSKEY SAVED":
            sys.exit("No save confirmation from board.")
    print("Board confirmed that api_key.txt was saved to the TF card.")


if __name__ == "__main__":
    main()
