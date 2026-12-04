# Legend Of Zelda OOT Remake Photomode 1.0.2

Safety fixes for AMD graphics (for example the ROG Ally), for Longshot v3.2.0.

## Fixed

- **The game could close when photomode hooked in on AMD graphics.** Photomode prepares its blur shader in the background
  shortly after the game starts. That preparation described the shader's inputs wrongly (4 where the shader uses 5).
  NVIDIA's driver ignores this, AMD's may not. It now matches the shader.
- Blur shader compiles now run one at a time, with more room for the graphics driver's compiler. This helps PCs with less
  memory, such as handhelds.
- If the graphics card is still busy with photomode's previous frame after 2 seconds, photomode now skips that frame
  instead of reusing parts the card is still working on.

These fixes were checked on NVIDIA only. If photomode still closes the game on AMD graphics, please open an issue at
https://github.com/itsthejimjamYT/oot-photomode/issues and attach `pm_core.longshot.log` from the photomode folder.

## Install

- **Easiest:** close the game, copy the new files over your old photomode folder, then play as before.
- **Or a new folder:** unzip it anywhere outside the game's folder, start Longshot, double-click the new
  `Legend Of Zelda OOT Remake Photomode.exe`, and restart the game once when it asks (photomode's loader is pointed at the
  new folder).

## License

GPL-3.0. This project contains no code or data from the game, Longshot or Hookshot.
