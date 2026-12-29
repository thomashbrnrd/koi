---
layout: page
title: Install Koï
permalink: /install.html
redirect_from: /installer.html
description: How to install Koï on Mac, Windows and Linux.
---
# Install Koï

Koï is at an early stage. It contains no games: you need your own copies, as .nsp files, and the `prod.keys` file of your console.

## On a Mac

You need a Mac with Apple silicon (M1 or later) and macOS 15 or later.

1. Download [Koï for Mac](https://github.com/{{ site.repository }}/releases/latest/download/Koi-Mac.dmg), open it, and drag Koï into Applications.
2. Open Koï. The first time, macOS blocks it, because Koï is not signed with an Apple developer account. Go to System Settings > Privacy & Security, scroll down, and click "Open Anyway" next to Koï.
3. Choose "Add games", then the folder with your games. The covers come by themselves.
4. Choose a game, then "Install the game". It takes 5 to 15 minutes, once per game. Then choose "Play".

Installing a game needs free space: about twice the size of the game, plus 5 GB.

## On Windows

You need Windows 10 or 11, a processor from 2015 or later (with AVX2), and a graphics card with an up-to-date driver: [which PC do you need?](performance.html) This version is young: only one PC has been tried, with a GeForce RTX 4060, and not yet with a real controller.

1. Download [Koï for Windows](https://github.com/{{ site.repository }}/releases/latest/download/Koi-Windows.exe) and open it. Windows warns you, because Koï is not signed: choose "More info", then "Run anyway".
2. Then do as on a Mac, from step 3. Installing a game takes about twice its size, plus 8 GB.

## On Linux

**Games do not run there yet.** Koï opens, finds your games and shows their covers. It is an early version, for those who want to follow along.

On a 64-bit PC, download [Koï for Linux](https://github.com/{{ site.repository }}/releases/latest/download/Koi-Linux.flatpak) and open it with your software store, or run `flatpak install Koi-Linux.flatpak`.

## Your controller

Plug in your controller, or pair it in the Bluetooth settings of your computer. The bottom of the menu shows the controllers connected, up to four.

**No controller yet?** We suggest the [8BitDo Pro 2](https://www.8bitdo.com/pro2), with grips, more comfortable for long games, or the [8BitDo SN30 Pro](https://www.8bitdo.com/sn30-pro-g-classic-or-sn30-pro-sn), small and easy to take along. Their buttons are placed as on the console, and both have a Home button.

- **Who plays:** when a game asks, each player presses L and R together. The first one is player 1.
- **Pause:** the Home button brings you back to Koï, and the game waits. From there, A resumes it and X closes it. Save in the game before you close it.

## A game does not appear

- **Its format:** Koï reads .nsp files. The .xci and .nsz formats are not read yet.
- **Your keys:** Koï looks for `prod.keys` in the folder of your games, then in those of Ryujinx and Eden. If a recent game is missing, your keys may be older than the game.
- **Its base game:** an update alone cannot be played. Add the game itself too.

## Good to know

- **Which games work:** very few for now. [The games section](./#games) says how far Koï goes.
- **Language:** Koï follows your system, in English or French, and so do the games that have it. The settings let you choose another.
- **Resolution:** games run in 1080p. The settings also offer 1440p, and the size of your screen, such as 4K: sharper but slower.
- **Updates:** when a new version is out, an "Update Koï" button appears at the bottom of the menu. Koï then updates itself, only if you say so. On Linux, it opens the page to download it from. Versions up to 0.8 have no such button: download the new one, as in step 1. [What each version brings](changelog.html).
- **Privacy:** Koï downloads the covers of your games from Nintendo's servers. It also looks on GitHub for a new version of itself. It sends nothing else.

## Uninstall

On a Mac, quit Koï and move it to the Trash, then do the same with the folder `Library/Application Support/Koi` of your account. On Windows, uninstall Koï in the settings, then delete the folder `%LOCALAPPDATA%\Koi`. That folder holds the installed games **and your saves**. Your own game files are not touched.

Something wrong? [Open an issue](https://github.com/{{ site.repository }}/issues).
