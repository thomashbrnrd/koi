# Koï: play your Switch games on your computer

Koï brings the games you own together in a menu made for the TV and a controller. Choose one, install it once, and play it in the same window, alone or with up to four players.

**[Download for Mac](https://github.com/thomashbrnrd/koi/releases/latest/download/Koi-Mac.dmg)** **[Download for Windows](https://github.com/thomashbrnrd/koi/releases/latest/download/Koi-Windows.exe)** **[How to install](https://thomashbrnrd.github.io/koi/install.html)**

*For Mac (macOS 15 or later, on Apple silicon) and for Windows 10 or 11. On Linux, Koï opens and shows your games, but does not run them yet. No games included. Koï is at an early stage: one game is fully playable, [most others are not yet](#games). The menus are in English or French.*

<picture><source srcset="images/koi-menu-dark.webp" media="(prefers-color-scheme: dark)"><img src="images/koi-menu.webp" alt="Koï's menu, with made-up games"></picture>

## The menus

<table>
<tr>
<td width="50%" valign="top"><picture><source srcset="images/koi-install-dark.webp" media="(prefers-color-scheme: dark)"><img src="images/koi-install.webp" alt="A game being installed, with its progress" width="100%"></picture><br><b>Install, then play</b><br>Choose the folder with your games: their names and covers come by themselves. Each game is installed once, in 5 to 15 minutes.</td>
<td width="50%" valign="top"><picture><source srcset="images/koi-pause-dark.webp" media="(prefers-color-scheme: dark)"><img src="images/koi-pause.webp" alt="The menu with a paused game, which can be resumed or closed" width="100%"></picture><br><b>Home button</b><br>Press Home on the controller to pause the game and come back to Koï, then resume or close it.</td>
</tr>
<tr>
<td width="50%" valign="top"><picture><source srcset="images/koi-players-dark.webp" media="(prefers-color-scheme: dark)"><img src="images/koi-players.webp" alt="Three players seated with their controllers, and a fourth place still free" width="100%"></picture><br><b>Up to four players</b><br>When a game asks who is playing, everyone presses L and R on their controller to take a place.</td>
<td width="50%" valign="top"><picture><source srcset="images/koi-settings-dark.webp" media="(prefers-color-scheme: dark)"><img src="images/koi-settings.webp" alt="Six settings, among them the appearance and the resolution of the games" width="100%"></picture><br><b>Few settings</b><br>1080p or your screen's own size, up to 4K, light or dark, menu sounds, confirm button, full screen, English or French. The resolution can be changed during a game.</td>
</tr>
</table>

## Games

Few games work today:

- **One is fully playable:** a racing game, alone or with up to four players on a split screen.
- **One is on its way:** a large adventure game runs from its opening to the outdoors, close to 60 frames per second on an M4 or on a PC with a GeForce RTX 4060. The rest has not been tried.
- **Another has just started:** a platform game runs at 60 frames per second in its first levels. The rest has not been tried.
- **The others** mostly stop before you can play.

[The table of the games tried](https://thomashbrnrd.github.io/koi/performance.html#the-games) says how far each one plays, and how fast.

Add-ons are read too: put their files with your games, and Koï adds them, even to a game already installed. Only the racing game's have been tried.

Not supported yet in any game: motion controls.

## Before you start

- **Computer**<br>A Mac with Apple silicon (M1 or later) and macOS 15 or later. Or a PC with Windows 10 or 11, a processor from 2015 or later (with AVX2) and a graphics card with an up-to-date driver: [which PC do you need?](https://thomashbrnrd.github.io/koi/performance.html) So far, only one has been tried, with an RTX 4060. There is nothing else to install.
- **Games**<br>Your own copies, as .nsp or .xci files, or compressed ones (.nsz, .xcz), with their updates and add-ons.
- **Keys**<br>The `prod.keys` file of your own console. Koï does not provide it. No firmware is needed.
- **Privacy**<br>Your games are read on your computer and never leave it. Koï only downloads their covers, from Nintendo's servers, and its own new versions, from GitHub.

## Performance

Koï is not an emulator: a Switch game is ARM code, which an Apple silicon Mac can run directly. For a PC, Koï translates that code once, when you install the game, into a program made for its processor. It also translates the game's graphics, for Metal or Vulkan, and replaces the console's system. [How it works, in one diagram](https://thomashbrnrd.github.io/koi/how-it-works.html)

| The racing game | Koï | Ryujinx 1.4.0 |
| :-- | --: | --: |
| Frames per second | 60 | 60 |
| Processor (one core = 100%) | 52% | 132% |
| Memory | 2.7 GB | 7.9 GB |

*The title screen's demo race, on the same Mac. One run each, on a random circuit: an order of magnitude, not a benchmark. In 4K, a race runs at 60 frames per second on an M4, and on a PC with a Ryzen 5 5600 and an RTX 4060. [Each game in detail](https://thomashbrnrd.github.io/koi/performance.html) · [All measurements and known defects](https://github.com/thomashbrnrd/koi/blob/main/ENGINE.md)*

## What comes next

More games, motion controls, and running games on Linux.

## About the project

Koï is a personal, open source project under the [MIT license](https://github.com/thomashbrnrd/koi/blob/main/LICENSE). [Its engine](https://github.com/thomashbrnrd/koi/blob/main/engine/README.md) is a separate program, based on [nxnative](https://github.com/stonejing/nxnative) and on the shader translator of Eden and yuzu: its programs are distributed under the GPL-3.0.

<!-- on GitHub only -->

## Build from source

On macOS 15 or later, with Xcode's command line tools, CMake, Ninja and [micromamba](https://mamba.readthedocs.io/en/latest/installation/micromamba-installation.html):

```sh
micromamba create -y -p engine/build/env -f engine/environment.yml   # once
app/build.sh
open build/Koi.app
```

The menu alone, `app/web/index.html`, also opens in a browser, with made-up games. `tools/preview_site.sh` shows the website, whose home page is this file.

## Contribute

1. Turn on the check of commit messages: `git config core.hooksPath tools/hooks`.
2. Lay out the code with `app/check.sh --fix` (it needs Node.js and [uv](https://docs.astral.sh/uv/)).
3. Write [conventional commits](https://www.conventionalcommits.org) in English, with their [gitmoji](https://gitmoji.dev). On `main`, a `feat`, a `fix` or a `perf` publishes a new version, and its text becomes the release note: write what a player will notice.

Nothing from a game may enter the repository: no game, key or cover.

## Legal

Koï contains no game, key or cover. You need your own copies.

Not affiliated with or endorsed by Nintendo. Game names belong to their owners.
