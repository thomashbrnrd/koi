---
layout: page
title: Performance
permalink: /performance.html
description: How fast Koï runs games on a PC, game by game, and the computer you need.
---
# Performance

Every figure of the two games that work, on a PC, and the computer you need. [How it is measured](#how-it-is-measured)

## Which PC do you need?

| | Minimum, for 1080p | Recommended, up to 4K |
| :-- | :-- | :-- |
| Processor | 4 recent cores, with AVX2 | 6 cores, such as a Ryzen 5 5600 |
| Graphics card | 4 GB, such as a GeForce GTX 1650 Super | 8 GB, such as a GeForce RTX 4060 |
| Memory | 16 GB: installing a game takes up to 7 GB | 16 GB |
| System | Windows 10 or 11, 64-bit | Windows 11 |
| Free space | twice the size of each game, plus 8 GB | the same, on an SSD |

*Only the recommended PC has really been tried. The minimum is an estimate, made by slowing that PC down. No AMD or Intel graphics card has been tried yet: [tell us how yours does](https://github.com/{{ site.repository }}/issues).*

## The racing game

Playable: a steady 60 frames per second, up to four players.

| | One player, 1080p | One player, 4K | Four players, 1440p |
| :-- | --: | --: | --: |
| Frames per second | 60.0 | 60.0 | 60.0 |
| Frame time, median (P50) | 16.7 ms | 16.7 ms | 16.7 ms |
| Frame time, P95 | 17.2 ms | 17.2 ms | 18.2 ms |
| Frame time, P99 | 17.4 ms | 17.4 ms | 18.8 ms |
| Longest frame | 23.1 ms | 20.5 ms | 24.8 ms |
| Frames over 25 ms | 0% | 0% | 0% |
| Processor (one core = 100%) | 74% | – | 102% |
| Memory | 2.4 GB | 2.4 GB | 2.5 GB |
| Graphics memory | 1.1 GB | 1.5 GB | 1.1 GB |

From a key press to the change on the screen: 67 ms at the median, 85 ms at P95, in the pause menu.

## The adventure game

On its way: only its opening and the first outdoor area have been tried. Large towns and forests may be slower.

| | Outdoors, 1080p | Outdoors, 4K |
| :-- | --: | --: |
| Frames per second | 59.2 | 59.2 |
| Frame time, median (P50) | 16.6 ms | 16.6 ms |
| Frame time, P95 | 20.6 ms | 20.6 ms |
| Frame time, P99 | 27.4 ms | 29.8 ms |
| Longest frame | 49.8 ms | 38.4 ms |
| Frames over 25 ms | 1.5% | 1.3% |
| Processor (one core = 100%) | 388% | 365% |
| Memory | 3.1 GB | 3.1 GB |
| Graphics memory | 0.9 GB | 1.2 GB |

In 4K, its scenes are drawn at 3200 × 1800 and shown at 3840 × 2160: the game itself uses 1600 × 900 on the console, and Koï doubles it.

## On a weaker PC

The same PC, slowed down on purpose. Frames per second, on average:

| | Racing game, 1080p | Adventure game, 1080p | Adventure game, 4K |
| :-- | --: | --: | --: |
| As it is | 60 | 59 | 59 |
| Graphics chip held at 600 MHz, about a quarter of its speed | 60 | 59 | 46 |
| Four cores | 60 | 60 | – |
| Two cores, four threads | 60 | 50 | – |

Its graphics memory was not slowed down, and its cores are fast: an old computer with the same numbers on paper may do worse.

## How it is measured

- **The PC:** Ryzen 5 5600, 16 GB of memory, GeForce RTX 4060 with 8 GB, Windows 11. Measured on 29 December 2026.
- **The play:** a script plays for about a minute, and 49 seconds are kept, once per column. Loading is left out: a race or a new place can stop for 0.1 to 0.4 seconds the first time.
- **Frame time:** the time between two images. 16.7 ms is a perfect 60 frames per second. P99 means that 99 images out of 100 are at least that quick: the closer to 16.7, the smoother.
- **Key press to screen:** 60 presses on a keyboard, watched on the PC's own output. It adds up to 17 ms of its own, and leaves out the delay of your screen and controller.
- **On a Mac:** the same detail has not been measured yet. [What is known](https://github.com/{{ site.repository }}/blob/main/ENGINE.md)
