<h1 align="center">FH2 Repair Save Game</h1>

Brings back the **car pictures in My Cars** for **Forza Horizon 2** on PC (Azimuth). Cars whose picture has gone missing
from your save show as an empty white tile; this mod has the game draw each of them a new one, with its own paint and
livery, the way the game does after a paint job.

RepairSaveGame is a mod for the [FH2 Mod Platform](https://github.com/Trinculo54/fh2-mod-platform).

![GridCarMenu](gcm.png)

## Why pictures go missing

Each car in your garage has its picture saved as a small save file of its own (`GarageThumbnail_<car>_<date>` in
Azimuth's saves folder), and your profile only remembers its name. When that file isn't there, the tile is blank:

- **Saves imported from Xbox cloud saves**: the pictures come along in the Xbox layout (`...,savedgame` folders), which
  Azimuth doesn't read.
- **A save restored from a backup**: the backup can be older than some of the pictures, or not have them.
- **A save Azimuth lost or corrupted**: the profile survives, a picture doesn't.

## What it does

- **No more blank tiles**: while a car has no picture, its tile shows the car's stock picture instead.
- **New pictures**: while a menu that shows your garage's cars (My Cars, a race's car picker) is open, the mod has the game render a
  new picture for each car it showed without one, one car at a time (about 4 seconds each), and save it into your
  profile as the game's own. The next time the menu opens, the cars show their new pictures.
- **Only what's missing**: a car whose picture is there is left alone. Each car is done once per session.
- **Your save stays the game's**: the mod never writes to the save itself. The game makes the picture and saves it
  with your profile, as after a paint job. The mod only reads the save, to see which cars are missing a picture.

The pictures are made for the cars the menu shows. A car you never scroll to in a menu isn't done until you do.

## Installing

You need Azimuth. Extract the release zip into your Azimuth folder (the one with `azimuth.exe`), so you end up with:

```
DWrite.dll                    the FH2 Mod Platform
fh2-mods\RepairSaveGame.dll   this mod
```

If another mod has already installed a newer FH2 Mod Platform, keep the newer `DWrite.dll`. If you have a
`d3dcompiler_47.dll` from an older mod, it can stay; it's simply not used.

Then start the game and open **My Cars**. The blank tiles show their cars straight away; leave the menu open for a
moment while the new pictures are made (`fh2-mods\platform.log` lists each one), then close and reopen it.

To remove it, delete `fh2-mods\RepairSaveGame.dll`. The pictures it had made stay: they're the game's own.

Making a backup of your save first is a good idea, as with any mod that has the game save something (the
[Auto Backup](https://github.com/qiangqiang101/FH2-AutoBackupSaveGame) mod does it at every start).

## Good to know

- **A car bought this session** isn't matched until the next start (the mod reads your garage from the save on disk
  when a menu first opens).
- **Car packs' cars** with no stock picture of their own stay blank until their new picture is made.
- If something goes wrong (a picture that doesn't come within a minute, or the game refusing), the mod stops for the
  rest of the session and says why in `fh2-mods\platform.log`, under `[RepairSaveGame]`.

## Building

You need CMake, Ninja and [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (on Windows or Linux), and the platform
submodule:

```
git clone --recursive https://github.com/qiangqiang101/FH2-RepairSaveGame.git
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=fh2-mod-platform/cmake/mingw-w64-x86_64.cmake
cmake --build build --target repairsavegame fh2mod_platform
```

This gives `build/RepairSaveGame.dll` and the platform's `build/fh2-mod-platform/DWrite.dll`.

The CI ([.github/workflows/build.yml](.github/workflows/build.yml)) builds on every manual run (Actions > Build > Run
workflow, as an artifact) and on a published release, attaching `RepairSaveGame-vX.Y.Z.zip`. The release tag has to
match `VERSION` in `CMakeLists.txt`.

### How it works

All of it is in [src/repairsavegame.cpp](src/repairsavegame.cpp):

- The game turns a picture name into the file to load at game+0x26E290. The mod hooks it: for a
  `CS:GarageThumbnail_...` name whose container has no readable `smallThumb.png` under
  `data\titles\1A96545B\saves\player-N\<name>\revisions\<n>\data\`, it hands the game the car's stock picture
  (`Data_Car.Thumbnail` in `media\stripped\gamedbRC.slt`) and queues the car.
- The car's garage id comes from the newest `PlayerDatabase` in the saves (`Career_Garage.Thumbnail`), read with
  Windows' own `winsqlite3.dll` from a copy without its 8-byte `ssmc` header.
- New pictures are made as the game's "Saving" pop-up (game+0xE10C20) does after a paint job, from the car pages'
  update (game+0xCAE2D0, the UI thread): the picture renderer switched on (the thumbnail manager's +0xA0 and
  game+0x2CE0C0, once the render state is idle), the car loaded (`Garage::GetCar`, game+0x2DADD0), its
  `GarageThumbnailAsyncSaveTask` made (game+0x2E1E10) and run on a save-task runner of the mod's own (game+0x33B660,
  +0x33ECF0, stepped with +0x351D50 until +0x347A00), then the renderer switched off again (game+0xE1F6D0) if the mod
  switched it on. The task renders the car, writes the new container and points the car's `Thumbnail` at it.

## License

[MIT](LICENSE). The FH2 Mod Platform and MinHook have their own licenses, in the release zip.
