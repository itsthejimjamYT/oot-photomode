Legend Of Zelda OOT Remake Photomode
====================================

A photo mode for Longshot, the Ocarina of Time PC recompilation: a free camera, a true
freeze, real lens blur, camera settings (focal length, aperture, shutter, ISO), lights,
characters, poses and expressions, items, weather, time of day, a photo editor, save
states, a replay system with a timeline (record gameplay, then film it again from any
angle) and video recording with the game's sound.

Made for and tested with Longshot v4.0.0. Longshot v3.2.0 also works. Other versions may
work; features that do not recognise the game's version switch themselves off. Hookshot
is found too, but it is no longer tested.

Photomode does not change your saves or game files. The only things
it adds to a game folder are two small files (winmm.dll and pm_loader.txt) next to the
game's exe, and the uninstall below takes them out again.


Install & Setup
---------------
IMPORTANT: Extract the whole zip to its own folder first (for example, on your Desktop
or in Documents). Do NOT run the exe from inside the zip, and do NOT put these files
inside Longshot's folder.

First-Time Setup (one time only):
1. Start Longshot normally.
2. Double-click "Legend Of Zelda OOT Remake Photomode.exe".
   It will automatically find Longshot, copy two small loader files (winmm.dll and
   pm_loader.txt) into Longshot's game folder, and tell you to restart the game.
   (Longshot 4 keeps its game in %LOCALAPPDATA%\Longshot\data\versions\...; the loader
   goes next to longshot-game.exe there.)
   (This one-time restart is required because Longshot uses Vulkan, which must load
   photomode when the game starts.)
3. Close Longshot completely.
4. Start Longshot again.
5. Double-click "Legend Of Zelda OOT Remake Photomode.exe" again.
   It will say "Hooked into Longshot. Press F10 in the game for the camera."
   You are now set up — press F10 in-game to open photomode!

Every Time You Play After That:
1. Start Longshot normally (no restart needed anymore).
2. Double-click "Legend Of Zelda OOT Remake Photomode.exe" — it says "Hooked into
   Longshot" and closes. Press F10 in-game to use photomode.
   (Tip: you can also open the Photomode exe first and then start Longshot; it will
   wait and hook automatically.)

Note: If you ever move this Photomode folder somewhere else on your PC, just run the
exe once and restart Longshot once so it updates the folder path. The same after a
Longshot update: the new version has its own folder, so the exe sets the loader up
there and asks for one restart.


Using it
--------
F10          camera on / off
Tab          menu
WASD         fly; E / Space up, Q / Shift down, Ctrl fast, Alt slow
Mouse wheel  zoom; Alt + wheel flight speed, Ctrl + wheel look speed
Z / C        roll the camera, V levels it
F            focus on what the mouse points at
F8           take a photo
X            freeze time
P            hide photomode (also the HIDE PHOTOMODE button); P or Tab brings it back
F11          record gameplay for the Replay tab (press again to stop and name it)
B            blur preview on / off
K            snap the selected light to the camera
Ctrl+Z       undo in the Studio (Ctrl+Y redo)
Ctrl+H       list and rebind every key (click any key to change; combos supported)

Photos are saved in the "captures" folder next to the exe, unless you pick another
folder in the menu. Your settings are kept in photomode.ini in this folder. Camera
settings start fresh each time the game starts; save states keep a whole setup.


Good to know
------------
- Blur loading: the first time after installing (and after a graphics driver update)
  the blur needs a minute or two to get ready. A note at the top of the screen counts
  down. Everything else works meanwhile.
- Poses: Advanced Settings > Build Pose Bank records the game's own poses and faces on
  your PC so they hold still and can be used on other characters. It takes about
  15 minutes, once: open the camera close to Link, somewhere open, with time running
  and no characters added. Without it, poses still work but play as the game's
  animations.
- Bigger photos (Photo Size 2x and up) are taken as tiles and stitched; they take
  longer and need more memory.
- Replay tab: press F11 while playing to record gameplay, then pick the take on the
  timeline and film it again: camera keys, several cameras with cuts, zoom and focus
  keys (focus can follow the + mark, Link, or a target such as a monster). EXPORT VIDEO
  writes an .mp4 with the game's sound into your photo folder, in the shape of the
  aspect ratio you picked (no black bars). Timelines can be saved in the ... menu.
- A replay redraws the characters the game showed while you recorded. Characters the
  game was not showing (off screen) are moved along their recorded path with a walk or
  idle loop of their own, so they may not match the game exactly.
- While the camera is up Link takes no damage.


Uninstall
---------
1. Close the game.
2. Double-click Uninstall.cmd. It takes the loader out of every game folder photomode
   set itself up in.
3. Delete this folder.


Notes
-----
- Photomode does not hook games that run anti-cheat, and it is not for online play.
- If a game folder already has a winmm.dll from another mod, photomode leaves it alone
  and tells you so.
- Longshot and Hookshot are separate projects by other people. This photo mode is not
  part of them and contains none of their code or of the original game's data.
- Photomode is open-source software licensed under the GNU General Public License v3.0
  (see LICENSE.txt). Third-party library notices are in THIRD_PARTY_NOTICES.txt.
