# inputs.py "<step>;<step>…": plays the game started by play.cmd. Steps: <buttons and sticks, joined by &> [seconds], wait <seconds>, shot <name>, quit
import os
import sys
import time

CTL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ctl")
BUTTONS = {
    n: 1 << i
    for i, n in enumerate(
        [
            "A",
            "B",
            "X",
            "Y",
            "L3",
            "R3",
            "L",
            "R",
            "ZL",
            "ZR",
            "+",
            "-",
            "left",
            "up",
            "right",
            "down",
        ]
    )
}
STICKS = {
    "fwd": (0, 32767, 0, 0),
    "back": (0, -32767, 0, 0),
    "lf": (-32767, 0, 0, 0),
    "rt": (32767, 0, 0, 0),
    "camL": (0, 0, -32767, 0),
    "camR": (0, 0, 32767, 0),
}


def put(name, text):  # (whole at once: the engine reads it at any moment)
    with open(f"{CTL}/new.tmp", "w") as f:
        f.write(text)
    for _ in range(50):
        try:
            return os.replace(f"{CTL}/new.tmp", f"{CTL}/{name}")
        except PermissionError:
            time.sleep(0.005)


def pad(buttons=0, sticks=(0, 0, 0, 0)):
    put("pad.txt", f"{buttons:x} {' '.join(map(str, sticks))}")


for step in sys.argv[1].split(";"):
    word, *rest = step.split()
    if word == "wait":
        time.sleep(float(rest[0]))
    elif word == "quit":
        put("quit.req", "")
    elif word == "shot":
        put("shot.req", rest[0])
        end = time.time() + 4
        while time.time() < end and (
            os.path.exists(f"{CTL}/shot.req")
            or not os.path.exists(f"{CTL}/{rest[0]}.png")
        ):
            time.sleep(0.03)
    else:
        keys = word.split("&")
        pad(
            sum(BUTTONS.get(k, 0) for k in keys),
            [sum(v) for v in zip(*(STICKS.get(k, (0, 0, 0, 0)) for k in keys))],
        )
        time.sleep(float(rest[0]) if rest else 0.12)
        pad()
        time.sleep(0.25)
