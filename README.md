# Legend Of Zelda OOT Remake Photomode

A photo mode for **Longshot**, the Ocarina of Time PC recompilation.

[![Watch the showcase video](https://img.youtube.com/vi/-8OQJO_Gkyg/maxresdefault.jpg)](https://youtu.be/-8OQJO_Gkyg)

**[Watch the showcase video on YouTube](https://youtu.be/-8OQJO_Gkyg)**

- Free camera with real camera settings: focal length, aperture, shutter, ISO
- True freeze, real lens blur, big tiled photos
- Studio: add characters, poses, expressions, items, backdrops and effects
- Lights, weather, time of day
- A photo editor with recipes, masks and LUTs
- Save states
- Replay: record gameplay, then film it again on a timeline with several cameras, cuts, zoom and focus keys
- Video export with the game's sound, in the aspect ratio you pick

Made for and tested with Longshot v4.0.0 (v3.2.0 also works).

## Photos taken with it

<p>
  <img src="release/screenshots/link-castle.jpg" width="100%" alt="Link cheering in a field in front of the castle">
</p>
<p>
  <img src="release/screenshots/link-flowers.jpg" width="24%" alt="Link making a peace sign among flowers">
  <img src="release/screenshots/link-tavern.jpg" width="24%" alt="Link raising a mug with Navi beside him">
  <img src="release/screenshots/nabooru-backdrop.jpg" width="24%" alt="Nabooru posed against a black backdrop">
  <img src="release/screenshots/bombchu-keeper.jpg" width="24%" alt="A shopkeeper at her counter">
</p>
<p>
  <img src="release/screenshots/group.jpg" width="49%" alt="A group photo of spawned characters">
  <img src="release/screenshots/death-mountain.jpg" width="49%" alt="Death Mountain at dusk">
</p>
<p>
  <img src="release/screenshots/link-epona.jpg" width="49%" alt="Link with a horse nuzzling him">
  <img src="release/screenshots/darunia.jpg" width="49%" alt="A close-up of Darunia lit in pink">
</p>

## Download and install

1. Get the zip from the [Releases](https://github.com/itsthejimjamYT/oot-photomode/releases) page and follow `README.txt` inside it.
2. Extract the files anywhere you want outside of the game's folder.
3. Start Longshot, then double-click `Legend Of Zelda OOT Remake Photomode.exe`.
4. This will install the mod. When prompted, restart the game.
5. Once you are back in the game, double-click the exe again, then press F10 to open photomode.

After that first install, each time you play: start Longshot, double-click the exe, press F10.

Photomode does not change your saves or game files. It adds two small loader files next to the game's
exe, and `Uninstall.cmd` removes them again.

## Longshot versions

Photomode is made for Longshot's **stable releases**, and each photomode release is tested with one of
them (this one: v4.0.0, also checked on v3.2.0). Nightly builds are not supported.

A Longshot update can move things photomode relies on, and a photomode update may come a little later
than Longshot's. On a version it was not made for:

- Photomode checks each part of the game before it touches it. A feature whose check fails switches
  itself off instead of running: Studio characters and poses, time of day, game weather and lights are
  the most likely to go missing.
- The camera, freeze, blur and photos are the most likely to keep working.
- Crashes or a photomode that does not open are possible. If that happens, run `Uninstall.cmd`, or stay
  on the Longshot version listed for the release until photomode is updated.

## Building from source

You need Windows, Visual Studio 2022 (C++ desktop workload), CMake 3.25 or newer, Ninja and vcpkg.

```powershell
$env:VCPKG_ROOT = 'C:\path\to\vcpkg'
.\build.ps1 core
```

The build lands in `dist\` and runs the logic tests at the end. `.\tools\make_release.ps1` then packs
the release folder and zip into `build\release\`.

Layout:

| Folder | What it is |
|---|---|
| `core\` | `pm_core.dll`: the photo mode itself (overlay, camera, film shader, Studio) |
| `core\src\HookshotAdapter.cpp` | everything specific to Hookshot / Longshot |
| `loader\` | the `winmm.dll` proxy that brings `pm_core.dll` in at game start |
| `launcher\` | the exe you double-click |
| `tests\` | logic and shader tests |

## Notes

- This project contains no code or data from Ocarina of Time, Longshot or Hookshot. You need your own
  copy of the game.
- Poses recorded with *Advanced Settings > Build Pose Bank* are made from your own game on your own PC
  and are not part of this repository.
- Longshot and Hookshot are separate projects by other people; this photo mode is not affiliated with
  them or with Nintendo.

## License

GPL-3.0, see [LICENSE.txt](LICENSE.txt). Third-party notices are in
[release/THIRD_PARTY_NOTICES.txt](release/THIRD_PARTY_NOTICES.txt).
