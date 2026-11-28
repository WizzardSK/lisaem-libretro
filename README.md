# LisaEm libretro core

An Apple Lisa 2 core for RetroArch and other libretro frontends, built from LisaEm (branch `unstable`) with its wxWidgets host replaced by `src/host/libretro/libretro.c`.

- **System files**: `system/lisa/341-0175-h` and `system/lisa/341-0176-h`, the two halves of the boot ROM from MAME's `lisa` set, or both merged into a 16 KB `system/lisa/boot.rom`.
- **Content**: a Lisa floppy image (DiskCopy 4.2: `.dc42`, `.image`, `.dc`, `.img`, `.dsk`), or an `.m3u` listing several. The core inserts the first one while the boot ROM runs and presses Apple-2, so the Lisa starts up from it. Without content the Lisa starts from the ProFile, or waits at its startup menu.
- **Files the core writes** (`saves/LisaEm/lisaem/`, the save directory RetroArch gives the core): a working copy of every floppy (the Lisa writes to its disks; the originals stay as they are), the 10 MB ProFile `lisaem-profile.dc42` and the parameter memory `lisaem.pram`. Deleting the ProFile gives a new, empty one.
- **Changing disks**: the Lisa ejects a disk itself when it is done with it or asks for another one. Then pick the next disk in RetroArch's Disc Control and insert it. While a disk is in the drive it cannot be ejected from the frontend, as on the real machine. A restart of the Lisa ejects the disk, as LisaEm does; the frontend's Reset powers it on again with the current disk.
- **Input**: keyboard (Ctrl or Win = Apple key, Alt = Option) and mouse; the RetroPad moves the mouse too (d-pad or left stick, A/B click).
- **Core options**: memory 512/1024/1536 KB, ProFile on/off, mouse speed.
- **Not supported**: savestates (LisaEm has no way to save the machine's state), serial ports and the printer.

LisaEm's own README, about the standalone emulator and its history, is [README-lisaem.md](README-lisaem.md); its notes for releases are in [README-for-release.md](README-for-release.md). LisaEm is © Ray Arachelian, released under the GNU GPL v3, as is this core.

Build: `make -f Makefile.libretro` (`platform=win` for Windows, `LISADEBUG=1` for LisaEm's debug log on stderr). CI builds Linux x86_64/aarch64 and Windows x86_64 (`.github/workflows/libretro.yml`).
