#!/usr/bin/env python3
"""Rewrites covers.txt, where to find the large cover of each game, from TitleDB (200 MB to download)."""

import json
import pathlib
import re
import urllib.request

covers = {}
for region in (
    "FR.fr",
    "US.en",
):  # the first one wins: some games have another picture in America
    with urllib.request.urlopen(
        f"https://raw.githubusercontent.com/blawar/titledb/master/{region}.json"
    ) as answer:
        for game in json.load(answer).values():
            picture = re.fullmatch(
                r"https://img-eshop\.cdn\.nintendo\.net/i/([0-9a-f]{64})\.jpg",
                game.get("iconUrl") or "",
            )
            if picture and re.fullmatch(r"[0-9A-Fa-f]{13}000", game.get("id") or ""):
                covers.setdefault(game["id"].lower(), picture[1])
lines = [
    "# From https://github.com/blawar/titledb, MIT License, Copyright (c) 2019 Blake Warner"
]
lines += [f"{id} {picture}" for id, picture in sorted(covers.items())]
pathlib.Path(__file__).with_name("covers.txt").write_text("\n".join(lines) + "\n")
print(len(covers), "covers")
