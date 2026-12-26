"""The Bluetooth remote's keys (agent/web/bt_hid.py), without Bluetooth: which key each TV button becomes, a key held
while the TV repeats its button, let go on the release, on another button or when the repeats stop."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "agent"))
from web.bt_hid import (CONSUMER, HOLD_S, KEYBOARD, REPORT_MAP, TEST_KEYS, Keys, key_for,  # noqa: E402
                        parse, report)

bad = []


def check(what, ok):
    print(("ok   " if ok else "FAIL ") + "bt-remote: " + what)
    if not ok:
        bad.append(what)


class Clock:
    t = 100.0

    def __call__(self):
        return self.t


def kbd(usage):
    return KEYBOARD, bytes([0, 0, usage, 0, 0, 0, 0, 0])


def cons(usage):
    return CONSUMER, usage.to_bytes(2, "little")


KUP = kbd(0)
CUP = cons(0)

check("the report map opens and closes its two collections", REPORT_MAP.count(0xA1) == 2 and REPORT_MAP[-1] == 0xC0
      and bytes([0x85, 0x01]) in REPORT_MAP and bytes([0x85, 0x02]) in REPORT_MAP)
check("arrows, OK and the digits are keyboard keys", key_for(0x01, "android") == (KEYBOARD, 0x52) and
      key_for(0x04, "pc") == (KEYBOARD, 0x4F) and key_for(0x00, "apple") == (KEYBOARD, 0x28) and
      key_for(0x20, "android") == (KEYBOARD, 0x27) and key_for(0x21, "android") == (KEYBOARD, 0x1E) and
      key_for(0x29, "android") == (KEYBOARD, 0x26))
check("Back: Android's own Back, Esc on an Apple TV and a computer", key_for(0x0D, "android") == (CONSUMER, 0x224)
      and key_for(0x0D, "apple") == (KEYBOARD, 0x29) and key_for(0x0D, "pc") == (KEYBOARD, 0x29))
check("Home and play/pause are media keys", key_for(0x09, "android") == (CONSUMER, 0x223) and
      key_for(0x44, "android") == key_for(0x46, "apple") == (CONSUMER, 0xCD))
check("the TV's own buttons and unknown ones are no key", all(key_for(c, "android") is None
      for c in (0x40, 0x41, 0x42, 0x43, 0x6B, 0x6C, 0x6D, 0x34, 0x69, 0x05, 0x7F)))
check("an unknown kind of device is taken as Android", key_for(0x0D, "toaster") == (CONSUMER, 0x224))
check("every Try button is a key", all(key_for(c, d) for _, _, c in TEST_KEYS for d in ("android", "apple", "pc")))
check("reports: keyboard 8 bytes, media 2", report((KEYBOARD, 0x52), True) == kbd(0x52) and
      report((KEYBOARD, 0x52), False) == KUP and report((CONSUMER, 0x224), True) == cons(0x224) and
      report((CONSUMER, 0x224), False) == CUP)
check("messages from the sender", parse("key 44:01") == b"\x44\x01" and parse("key 45") == b"\x45" and
      parse("pair") is None and parse("key zz") is None and parse("key ") is None and parse(None) is None)

clock = Clock()
k = Keys("android", clock)
check("a press: the key goes down", k.message(b"\x44\x01") == [kbd(0x52)])
clock.t += 0.4
check("the TV repeats it while held: nothing new", k.message(b"\x44\x01") == [] and k.tick() == [])
clock.t += 0.4
check("still held within the repeats", k.tick() == [])
check("the release: the key comes up", k.message(b"\x45") == [KUP] and k.held is None)
check("a release with nothing held: nothing", k.message(b"\x45") == [])
check("another button while one is held: up, then down", k.message(b"\x44\x01") == [kbd(0x52)] and
      k.message(b"\x44\x0d") == [KUP, cons(0x224)])
clock.t += HOLD_S + 0.1
check("the repeats stopped (a lost release): let go", k.tick() == [CUP] and k.tick() == [])
check("a button that is no key lets go of the held one", k.message(b"\x44\x02") == [kbd(0x51)] and
      k.message(b"\x44\x40") == [KUP])
check("Play and Deck Control are taps", k.message(b"\x41\x24") == [cons(0xCD), CUP] and
      k.message(b"\x42\x03") == [cons(0xB7), CUP] and k.message(b"\x41\x99") == [])
k = Keys("apple", clock)
check("Apple TV: Back is Esc", k.message(b"\x44\x0d") == [kbd(0x29)] and k.message(b"\x45") == [KUP])

print("bt-remote: %d failure%s" % (len(bad), "" if len(bad) == 1 else "s"))
sys.exit(1 if bad else 0)
