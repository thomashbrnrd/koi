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

## Mario Kart 8 Deluxe

Playable: a steady 60 frames per second, up to four players.

| | One player, 1080p | One player, 4K | Four players, 1440p* |
| :-- | --: | --: | --: |
| Frames per second, average | 60.0 | 60.0 | 60.0 |
| Frame time, median (P50) | 16.7 ms | 16.7 ms | 16.7 ms |
| Frame time, P95 | 17.3 ms | 17.2 ms | 18.2 ms |
| Frame time, P99 | 17.6 ms | 17.5 ms | 18.8 ms |
| Longest frame | 20.5 ms | 18.4 ms | 24.8 ms |
| Frames over 25 ms | 0% | 0% | 0% |
| Processor (one core = 100%) | 64% | 69% | 102% |
| Memory | 2.4 GB | 2.4 GB | 2.5 GB |
| Graphics memory | 0.6 GB | 1.0 GB | 1.1 GB |

From a key press to the change on the screen*: 67 ms at the median, 85 ms at P95, in the pause menu.

*\* Measured with Koï 0.8, not measured again since.*

## The Legend of Zelda: Breath of the Wild

On its way: only its opening and the first outdoor area have been tried. Large towns and forests may be slower.

| | Outdoors, 1080p | Outdoors, 4K |
| :-- | --: | --: |
| Frames per second, average | 60.0 | 60.0 |
| Frame time, median (P50) | 16.6 ms | 16.7 ms |
| Frame time, P95 | 18.2 ms | 18.2 ms |
| Frame time, P99 | 19.7 ms | 19.7 ms |
| Longest frame | 24.5 ms | 28.2 ms |
| Frames over 25 ms | 0% | 0.05% |
| Processor (one core = 100%) | 238% | 241% |
| Memory | 2.9 GB | 3.0 GB |
| Graphics memory | 0.7 GB | 1.1 GB |

In 4K, its scenes are drawn at 3200 × 1800 and shown at 3840 × 2160: the game itself uses 1600 × 900 on the console, and Koï doubles it.

## On a weaker PC

The same PC, slowed down on purpose, with Koï 0.8. Frames per second, on average:

| | Mario Kart, 1080p | Zelda, 1080p | Zelda, 4K |
| :-- | --: | --: | --: |
| As it is | 60 | 59 | 59 |
| Graphics chip held at 600 MHz, about a quarter of its speed | 60 | 59 | 46 |
| Four cores | 60 | 60 | – |
| Two cores, four threads | 60 | 50 | – |

Its graphics memory was not slowed down, and its cores are fast: an old computer with the same numbers on paper may do worse.

## How it is measured

- **The PC:** Ryzen 5 5600, 16 GB of memory, GeForce RTX 4060 with 8 GB, Windows 11. Measured on 29 December 2026.
- **The play:** Koï 0.12.2, full screen. A script plays, and 30 seconds are measured, once per column (Zelda in 4K twice: the run with the longest frame is shown). With Koï 0.8, it was 49 seconds. Loading is left out: a race or a new place can stop for 0.1 to 0.4 seconds the first time.
- **Frame time:** the time between two images. 16.7 ms is a perfect 60 frames per second. P99 means that 99 images out of 100 are at least that quick: the closer to 16.7, the smoother.
- **Key press to screen:** 60 presses on a keyboard, watched on the PC's own output. It adds up to 17 ms of its own, and leaves out the delay of your screen and controller.
- **On a Mac:** the same detail has not been measured yet. [What is known](https://github.com/{{ site.repository }}/blob/main/ENGINE.md)
