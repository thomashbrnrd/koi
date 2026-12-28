---
layout: page
title: Install Koï on a Mac
permalink: /install.html
redirect_from: /installer.html
description: How to install Koï and play your Switch games on an Apple silicon Mac.
---
# Install Koï

Koï is at an early stage. It contains no games: you need your own copies, as .nsp files, and the `prod.keys` file of your console.

## On a Mac

You need a Mac with Apple silicon (M1 or later) and macOS 15 or later.

1. Download [Koï for Mac](https://github.com/{{ site.repository }}/releases/latest/download/Koi-Mac.dmg), open it, and drag Koï into Applications.
2. Open Koï. The first time, macOS blocks it, because Koï is not signed with an Apple developer account. Go to System Settings > Privacy & Security, scroll down, and click "Open Anyway" next to Koï.
3. Choose "Add games", then the folder with your games. The covers come by themselves.
4. Choose a game, then "Install the game". It takes 5 to 10 minutes, once per game. Then choose "Play".

Installing a game needs free space: about twice the size of the game, plus 5 GB.

## Your controller

Plug in your controller, or pair it in the Bluetooth settings of your Mac. The bottom of the menu shows the controllers connected, up to four.

- **Who plays:** when a game asks, each player presses L and R together. The first one is player 1.
- **Pause:** the Home button brings you back to Koï, and the game waits. From there, A resumes it and X closes it. Save in the game before you close it.

## A game does not appear

- **Its format:** Koï reads .nsp files. The .xci and .nsz formats are not read yet.
- **Your keys:** Koï looks for `prod.keys` in the folder of your games, then in those of Ryujinx and Eden. If a recent game is missing, your keys may be older than the game.
- **Its base game:** an update alone cannot be played. Add the game itself too.

## Good to know

- **Which games work:** mostly Mario Kart 8 Deluxe, alone or with up to four players. [The list](./#games) says how far the others go.
- **Language:** Koï follows your system, in English or French, and so do the games that have it. The settings let you choose another.
- **Resolution:** games run in 1080p. The settings also offer 1440p and 4K, which are sharper but slower.
- **Updates:** Koï does not update itself: download the new version, as in step 1. [What each version brings](changelog.html).
- **Privacy:** Koï downloads the covers of your games from Nintendo's servers. It sends nothing else.

## Uninstall

Quit Koï and move it to the Trash, then do the same with the folder `Library/Application Support/Koi` of your account. That folder holds the installed games **and your saves**. Your own game files are not touched.

Something wrong? [Open an issue](https://github.com/{{ site.repository }}/issues).
