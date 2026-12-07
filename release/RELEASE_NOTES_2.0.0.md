# Legend Of Zelda OOT Remake Photomode 2.0.0

For **Longshot v4.0.0** (v3.2.0 still works).

## New

- **Longshot 4.0 support.** The exe finds Longshot 4's game in its new place and sets the loader up there (after a Longshot
  update, run the exe once more and restart the game once). Studio, game lights, time of day, weather and godmode all work on 4.0.
- **Replay tab.** Press **F11** while playing to record gameplay, then film it again from any angle on a timeline:
  - camera keys with smooth / linear / hold / ease moves, several cameras (a key on another camera is a cut to it),
  - Zoom and Focus tracks; focus can follow the **+ mark** (keys move it), **Link**, or a **Target** (whatever the + is on:
    a monster, a character, a thrown bomb),
  - play / pause with Space, I / O range, Home / End, undo / redo, foldable track groups,
  - change the time of day, weather and lights while a replay plays,
  - save timelines to work on later (the ... menu).
- **Video export** (EXPORT VIDEO on the timeline): an .mp4 at 30 or 60 fps with the game's sound, saved in your photo folder,
  in the shape of the aspect ratio you picked (ultrawide and vertical videos come out that shape, no black bars).
- **HIDE PHOTOMODE** button (or P): hides photomode's overlay while everything keeps running; the framing bars stay.
- Double exposure blends (Screen / Lighten / Darken) and a second-shot strength.
- Undo for lights; time of day is held when photomode opens; Realistic Exposure starts off.

## Fixed

- Taking a photo with frame generation on could hang the game.
- Clicks made in the LUT / recipe / folder picker were taken by photomode and the game.
- Lights drifting against the scene while the camera moves with frame generation on.
- Moving a wrist slider no longer makes the whole arm jump.

## Good to know

- A replay redraws what the game showed while you recorded. Characters the game was not showing (off screen) are moved along
  their recorded path with their own walk or idle loop, so they may not match exactly.
- If you turn on Longshot 4's sandbox option, photomode probably cannot load (not tested).

## Install

- **Updating:** close the game, copy the new files over your old photomode folder, start Longshot and double-click the exe.
  On Longshot 4 for the first time it sets the loader up and asks for one game restart.
- **New:** unzip anywhere outside the game's folder and follow README.txt.

## License

GPL-3.0. This project contains no code or data from the game, Longshot or Hookshot.
