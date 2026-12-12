#!/usr/bin/env python3
"""Write the Muse Gadget SDK token to the board over USB serial.

Prompts with getpass (no echo, nothing in shell history), sends
>sdk_token=<token> and prints the board's @-reply. The token itself
is never printed.
"""
import getpass
import sys
import time

import serial


def read_replies(ser, seconds):
    deadline = time.time() + seconds
    buf = b""
    replies = []
    while time.time() < deadline:
        chunk = ser.read(4096)
        if chunk:
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                text = line.decode("utf-8", "replace").strip()
                if text.startswith("@"):
                    replies.append(text)
                    print(text)
                    if text.startswith("@sdk_token"):
                        return replies
    return replies


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else ""
    if not port:
        print("No board port. Plug the board in or pass PORT=/dev/cu.xxx")
        return 1
    token = getpass.getpass("Paste SDK token (input hidden), then Enter: ").strip()
    if not token:
        print("Empty token, aborted.")
        return 1
    with serial.Serial(port, 115200, timeout=0.2) as ser:
        time.sleep(0.5)
        ser.reset_input_buffer()
        ser.write(b">version\n")
        ser.flush()
        print("Sent >version, waiting for reply...")
        read_replies(ser, 3)
        ser.write((">sdk_token=" + token + "\n").encode())
        ser.flush()
        print("Sent >sdk_token=..., waiting for @sdk_token ok ...")
        replies = read_replies(ser, 8)
    if any(r.startswith("@sdk_token ok") for r in replies):
        print("Token stored; board is restarting.")
        return 0
    print("No @sdk_token ok seen. Check the board is awake and retry,")
    print("or watch with: make monitor")
    return 1


if __name__ == "__main__":
    sys.exit(main())
