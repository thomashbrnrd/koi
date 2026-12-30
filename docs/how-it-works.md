---
layout: page
title: How it works
permalink: /how-it-works.html
description: How Koï runs a Switch game on a Mac or a PC without an emulator, in simple words and one diagram.
---
# How it works

A Switch game expects two things: the console's processor and the console's system. Koï gives it both on your computer. It prepares the game once, then runs it as a program of your computer: there is no emulator.

<img src="images/how-it-works.svg" width="560" alt="Installing, once per game: from your game and your keys, Koï takes the game's code, kept as it is on a Mac and translated on a PC, and its visual effects, translated for the graphics card. Playing: the app starts the engine, a separate program, which runs the game, replaces the console's system and draws in Koï's window, with Metal on a Mac and Vulkan on a PC." style="max-width: 100%; height: auto">

## Finding your games

You choose a folder. Koï opens each game file just enough to read its name, its version and its small picture. It then downloads the large cover, from Nintendo's servers, and keeps it.

## Installing a game

1. **Open the files.** Koï reads your game with the keys of your console, on your computer.
2. **Prepare the code.** The Switch has an ARM processor, and so does a Mac with Apple silicon: the game's code runs there as it is. A PC speaks another language, so Koï translates all of the code beforehand.
3. **Prepare the visual effects.** Light, water or shadows are small programs made for the console's graphics chip. Koï translates those it finds for your graphics card, and the others the first time they appear.

The result stays in Koï's folder, ready to start.

## Playing

- **The app** is what you see: the menu, the covers, the settings. It starts the game, pauses it and closes it.
- **The engine** runs the game. When the game asks the console to open a file, play a sound, read a controller or save, the engine answers in its place. When the game asks to draw, the engine passes it on to your graphics card, and the picture appears in Koï's window.

If you typed your name, at the top left of the menu, the app gives it to the engine when a game starts. Games that show the name of the player then show yours.

The two talk in short lines of text: "pause", "the Home button was pressed", "a game asks who is playing".

## Updating Koï

When it opens, Koï reads the list of its versions on GitHub. If there is a newer one, a button appears in the menu; nothing happens until you press it. Koï then downloads the new version, checks that it is whole, takes its place and opens again. Your games and saves are kept elsewhere, so they do not change.

To try it, start Koï with `KOI_PRETEND=0.0.1`: it takes itself for an old version.

## What keeps a game smooth

A game shows 60 images a second, so each one has to be ready in 16.7 thousandths of a second. Three ideas do most of the work:

- **Overlap.** In the heaviest games, the game prepares an image while the graphics card draws the one before.
- **Prepare early.** An effect made in the middle of a race is a pause you can feel. Koï makes as many as it can beforehand, and remembers those each game used.
- **Do not copy for nothing.** The engine often has to copy what the game wants to draw, because the game is about to change it. Copying only what changed is where many of the gains come from.

[The results, game by game](performance.html)

## Where things are kept

Everything is in one folder: `Library/Application Support/Koi` on a Mac, `%LOCALAPPDATA%\Koi` on Windows.

| | What it holds |
| :-- | :-- |
| `games` | The installed games, a folder each. If a game closes by itself, `run/log.txt` in its folder says what happened; `log.1.txt` to `log.10.txt` are the times before, the latest first |
| `saves` | Your saves, apart from the games |
| `covers` | The covers |
| `state.json` | Your settings, and your name |

Your own game files are only read, never changed.

## Mac, Windows and Linux

It is one project, with as much in common as possible:

| | Mac | Windows | Linux |
| :-- | :-- | :-- | :-- |
| Menu, installation, console's system | common | common | common |
| Window | its own | its own | its own |
| Game's code | runs as it is | translated | translated |
| Drawing | Metal | Vulkan | Vulkan |
| State | plays | plays | menu only, for now |

Drawing is written twice because Metal, the Mac's own way to use its graphics chip, is the fastest there, and Vulkan does the same job on a PC. A speed-up found on one side has to be brought to the other.

## In the code

| Folder | What it holds |
| :-- | :-- |
| [`app/`](https://github.com/thomashbrnrd/koi/tree/main/app) | The app. The menu is a web page, `web/`; what depends on the system is in `shell_*` |
| [`engine/pipeline/`](https://github.com/thomashbrnrd/koi/tree/main/engine/pipeline) | The installation: the code and the visual effects |
| [`engine/games/`](https://github.com/thomashbrnrd/koi/tree/main/engine/games) | What a game needs of its own: settings and small corrections, no content |
| [`engine/runtime64/`](https://github.com/thomashbrnrd/koi/tree/main/engine/runtime64) | The engine: the console's system in `services/`, drawing in `nvn/metal/` and `nvn/vulkan/` |

## How a new version is made

1. A change is tried on a branch, on real games.
2. Once on `main`, GitHub builds Koï for the three systems, then installs and opens it on Windows and on Linux.
3. If all three are good, the version is published with its notes. If one fails, nothing is.

## Going further

The app and the engine are two programs with [two licences](https://github.com/thomashbrnrd/koi/blob/main/engine/README.md#licences). What works, what does not and every measurement are in the [engine notes](https://github.com/thomashbrnrd/koi/blob/main/ENGINE.md).
