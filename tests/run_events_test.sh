#!/bin/sh
# Test of the events the in-game libraries send (native/rscore.c) for very large songs, without the
# game: tests/events_harness.c builds a 3-arrangement song and a 16-arrangement one with every name
# as long as the reader allows (and quotes and backslashes to escape), and receives their song,
# tone and state events. Expected: every event arrives and is valid JSON; the small song lists all
# 3 parts; the huge one lists only whole parts, as many as fit, and the log says how many. A second.
set -e
cd "$(dirname "$0")/.."
DATA=$(mktemp -d /tmp/rsc.XXXXXX)  # short: socket paths are limited to 104 characters
trap 'rm -rf "$DATA"' EXIT
clang -O1 -Wall -o "$DATA/harness" tests/events_harness.c native/rscore.c native/rsfile.c -lz
"$DATA/harness" "$DATA" small huge extended wide > "$DATA/events.txt"
python3 - "$DATA" <<'PY'
import json, sys
data = sys.argv[1]
fail = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    ok or fail.append(what)
lines = open(f"{data}/events.txt").read().splitlines()
events = []
for l in lines:
    try:
        events.append(json.loads(l))
    except ValueError as e:
        check(False, f"valid JSON ({e}): {l[:80]}...{l[-40:]}")
check(len(lines) == 19 and len(events) == 19,
      f"19 events (song, tone(s), state per song) arrive as valid JSON: {len(events)} of {len(lines)}")
by = {(e["event"], e.get("arrangement", "")[:5]): e for e in events}
small, huge = by.get(("song", "small"), {}), by.get(("song", "huge_"), {})
check([p["arrangement"] for p in small.get("parts", [])] == ["small_lead", "small_rhythm", "small_bass"]
      and small["parts"][0]["slots"] == {"Base": "small_clean", "A": "small_dist"}, "small song: all 3 parts")
hp = huge.get("parts", [])
check(0 < len(hp) < 16 and all(len(p["slots"]) == 5 and p["arrangement"].startswith("huge_part") for p in hp),
      f"huge song: only whole parts, as many as fit ({len(hp)} of 16)")
check(len(huge.get("tones", [])) == 5 and huge.get("song", "").startswith("Song0_"), "huge song: its tones and names")
state = by.get(("state", "huge_"), {})
check(state.get("tone", "").startswith("Tone1_") and state.get("time") == 2.5, "huge song: the state event is whole")
# An RS Extended Range chart's Tone_E..Tone_Z (rearmed-mods plays them): E and F followed, G (not named), H (no
# definition) and an id past Z change nothing.
ext = [e for e in events if e.get("arrangement") == "extended_lead"]
song = next((e for e in ext if e["event"] == "song"), {})
check([(t["slot"], t["tone"]) for t in song.get("tones", [])]
      == [("Base", "clean"), ("A", "dist"), ("E", "lead"), ("F", "solo"), ("H", "ghost")],
      "extended song: its tones Base, A, E, F and H")
check(song.get("parts", [{}])[0].get("slots") == {"Base": "clean", "A": "dist", "E": "lead", "F": "solo", "H": "ghost"},
      "extended song: its part's slots")
tones = [(e["time"], e["slot"], e["tone"]) for e in ext if e["event"] == "tone"]
check(tones == [(0.5, "Base", "clean"), (1.5, "A", "dist"), (2.5, "E", "lead"), (3.5, "E", "lead"),
                (4.5, "F", "solo"), (5.5, "F", "solo"), (6.5, "F", "solo"), (7.5, "A", "dist")],
      f"extended song: slot_at follows E and F only: {tones}")
wide = [e for e in events if e.get("arrangement") == "wide_lead"]
wsong = next((e for e in wide if e["event"] == "song"), {})
wt = [t["slot"] for t in wsong.get("tones", [])]
check(len(wide) == 3 and 5 < len(wt) < 27 and wt == ["Base"] + [chr(65 + i) for i in range(len(wt) - 1)],
      f"wide song (27 tones as long as can be): whole tones in order, as many as fit ({len(wt)} of 27)")
check(len(wsong.get("parts", [])) == len(hp), "wide song: its tones leave the parts their room")
wstate = next((e for e in wide if e["event"] == "state"), {})
check(wstate.get("time") == 2.5 and wstate.get("tone", "").startswith("Tone1_"), "wide song: the state event is whole")
log = open(f"{data}/events_harness.log").read()
check(f"warning: {len(wt)} of 27 tones of wide_lead fit in the event" in log, "the log says how many tones fit")
check(f"warning: {len(hp)} of 16 arrangements fit" in log, "the log says how many parts fit")
check(max(map(len, lines)) < 24576, f"every event fits the socket's send buffer ({max(map(len, lines))} bytes)")
sys.exit(1 if fail else 0)
PY
