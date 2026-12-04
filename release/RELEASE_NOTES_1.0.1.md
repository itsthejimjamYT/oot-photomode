# Legend Of Zelda OOT Remake Photomode 1.0.1

Fix for a missing **Studio** tab, for Longshot v3.2.0.

## Fixed

- **Studio tab missing, "The pose bank needs Longshot's Studio characters."** Longshot builds its game on your own PC,
  tuned for your CPU, so the game's code can look slightly different from one PC to another. Photomode checked that code
  against one PC's build and switched Studio off when it did not match. It now finds the game's functions by their names,
  which are the same on every PC.

## Install

- **Easiest:** close the game, copy the new files over your 1.0.0 folder, then play as before.
- **Or a new folder:** unzip it anywhere outside the game's folder, start Longshot, double-click the new
  `Legend Of Zelda OOT Remake Photomode.exe`, and restart the game once when it asks (photomode's loader is pointed at the
  new folder).

## License

GPL-3.0. This project contains no code or data from the game, Longshot or Hookshot.
