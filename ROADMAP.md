# Roadmap

Improvements we want but have not started. Once done, an entry leaves this page.

## Online saves

Put off on 2026-12-30. **Goal**: finish a game and find your save again, even on another computer, with nothing to set up.

Mako needs the same thing and goes first. The design, the reasons and what was ruled out are in [Mako's roadmap](https://github.com/thomashbrnrd/mako/blob/main/docs/roadmap.md#sauvegardes-en-ligne) (in French). In short: a hidden Google Drive folder that only the app can read, and that the player joins once by scanning a QR code.

What is specific to Koï:
- **Shared module**: `cloud.cpp`, the same file in both repositories. It only knows a folder and a game's name; here, `saves/<title ID>` in Koï's data folder.
- **When**: fetch before `play` opens the game, send once it has closed, even after a crash. The save on the computer stays the real one.
- **Network**: `shell::download` only fetches; sending has to be added on the three systems.
- **Players**: Koï plans to let you choose the player, each with their own saves. Each could have their own Google account, so the online layout needs a player ID from the start.
- **Size**: the only save measured is 6 MB compressed (2026-12-29), far more than a GameCube or Wii one. Send it only when it has changed.
- **Google**: Koï needs its own app declaration, so that the player sees "Koï" when accepting.
