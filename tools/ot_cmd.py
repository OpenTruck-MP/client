"""Send commands to the running opentruck core and print the log lines they produce.

usage: python tools/ot_cmd.py [--wait SECONDS] "<command>" ["<command>" ...]

Each command is written to %LOCALAPPDATA%\\opentruck\\cmd.txt (one per line, the core consumes the file), then the
new lines of opentruck.log are printed after --wait seconds (default 2). Commands are sent one at a time.
"""
import os
import sys
import time

DIR = os.path.join(os.environ["LOCALAPPDATA"], "opentruck")
CMD = os.path.join(DIR, "cmd.txt")
LOG = os.path.join(DIR, "opentruck.log")


def main():
    args = sys.argv[1:]
    wait = 2.0
    if len(args) >= 2 and args[0] == "--wait":
        wait = float(args[1])
        args = args[2:]
    if not args:
        print(__doc__)
        return 1
    for cmd in args:
        start = os.path.getsize(LOG)
        # wait for the core to consume a previous command file
        for _ in range(50):
            if not os.path.exists(CMD) or os.path.getsize(CMD) == 0:
                break
            time.sleep(0.1)
        with open(CMD, "a", encoding="utf-8") as f:
            f.write(cmd + "\n")
        time.sleep(wait)
        with open(LOG, "rb") as f:
            f.seek(start)
            out = f.read().decode("utf-8", "replace")
        print(f"=== {cmd}")
        print(out.rstrip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
