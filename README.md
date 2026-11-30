# kaiCake

kaiCake is a port of [OunceCake](https://github.com/misshexa66/OunceCake) that runs on the Switch 2 itself, from hbmenu. It dumps the unencrypted RomFS and ExeFS of your own games, updates and DLC to the SD card. The PC version runs over an RPC connection and serves the files over FTP.

Built with ounce-devkit (libounce + kaiHEN) from devkitPro.

## Disclaimer

Do NOT share any files you dump with this tool. Use it only with your own games on your own system. It does not contain or extract any keys. The system loads and decrypts the content as it normally would, and the tool copies the result.

## Requirements

- A Switch 2 running kaiHEN, with hbmenu.
- Enough free space on the SD card for the game you dump.

## Usage

1. Copy `kaiCake.nro` to `sdmc:/switch/`.
2. Start it from hbmenu.
3. Pick a game with the D-pad and press **A**, then choose:
   - **Dump everything**: dumps the base game, updates and DLC. Press **B** to cancel.
   - **Browse the files and pick what to dump**: shows the game in the layout below. **A** opens a folder, and on a file, dumps that file and keeps the browser open. **B** goes back up a folder (or cancels a file that is being dumped). A section such as `romfs` is opened when you enter it, so an update's RomFS can take a while to open.
4. The files are written to `sdmc:/kaicake/<title id>/`. Files you dump from the browser go to the same place as in a full dump:

```
base/program/0/romfs/...      base game RomFS (extracted files)
base/program/0/exefs/...      main, main.npdm, ...
base/program/0/logo/...
base/program/0/control/...    control.nacp, icons
base/program/0/manual/...     (and legal/, meta/)
updates/<version>/program/0/romfs/...   update composed on the base game
dlc/<dlc id>/<version>/base/program/<n>/romfs/...
dlc/<dlc id>/<version>/updates/<version>/program/<n>/romfs/...
dump-info.txt                 what was dumped, and what failed
```

A log is kept at `sdmc:/kaicake/kaicake.log`.

For NSO titles, open the title once before you dump it. Otherwise its license is not ready and the mount fails, as in the PC version.

## Differences from the PC version

- **Output.** Files are written to the SD card instead of served over FTP. `--tar` mode is gone. Files of 4 GiB or more are written as split ("concatenation") files when the SD card is FAT32.
- **How it gets its privileges.** The PC version took a promoted FS session from the ns2jb exploit. This version asks kaiHEN for the same things: `henGetFilesystemRoot` gives the FS proxy root, and `henGetServiceManager` gives an SM session with FS's identity. That SM session opens `ncm`, `lr`, `es`, `acc:su`, `ns:ro`, `fsp-ldr` and `fsp-pr`.
- **No FS memory writes.** The PC version rewrote FS's memory in three places. This port replaces each one with normal IPC:
  - **Copying pm's program registry (`fsp-pr`) object.** On Switch 2 firmware, `fsp-pr` is not a registered SM service (opening it returns 0x615), so homebrew has no way to reach it. Without it, FS composes an update with its base (**update RomFS** and **update manuals** that patch a base program) only while the system has that game's program registered, that is, while the game is running. Every other section is unaffected, and the log and `dump-info.txt` show which sections failed.
    Title takeover (starting kaiCake by holding **R** while you start the game) does not get around this on kaiHEN protocol 7. kaiCake does run as the game's process then, with the game's FS permissions, and it tries `OpenDataStorageByCurrentProcess` as the game itself would. FS refuses it with 0x1408 (lr `DebugProgramNotFound`), even with lr's program paths pointing at the base program on every storage. Running the game itself is not the same as kaiCake running under its program ID. Base RomFS, update ExeFS, and Switch 2 programs that come complete inside the update all dump normally.
  - **Setting a session's process ID to open the composed update RomFS.** This port registers the program and calls `OpenDataStorageByProgramId` on the FS root instead.
  - **Reading FS's program index map, to restore it later.** This port registers the mapping it needs but cannot restore the previous map. The system sets the map again the next time a game starts. Only multi-program games use this path.
- **Switch 2 Edition game cards.** The card's application holds only the Switch 1 program (index 0). The full Switch 2 program (index 1) arrives in the update package, with no base program at that index to patch. This port opens such a program on its own, like a base program. The PC version stopped with "No matching base program".
- **Errors don't stop the dump.** When a section fails, the dump moves on to the next section and records the failure in `dump-info.txt`.

## Building

With devkitPro's ounce-devkit installed (`ounce-devkit-version.txt` reports `20261115b`), from devkitPro's MSYS2 shell:

```
make
```

The Makefile includes `$(DEVKITPRO)/libounce/switch2_rules` and links `-lz -lnx`, which gives libounce.

## Source layout

| File | Ported from |
| --- | --- |
| `source/services.c` | `engine/session.cjs`: kaiHEN session, FS root, service opening |
| `source/content.c` | `engine/content.cjs`: ncm discovery, content resolution, game names |
| `source/mounts.c` | `engine/mounts.cjs` (`createGameFiles`), `engine/program.cjs`, `engine/fs-context.cjs`, `engine/dlc.cjs` |
| `source/game.c` | `prepareGame` in `engine/mounts.cjs` |
| `source/dump.c` | `readRomfs` in `engine/mounts.cjs`; replaces `engine/ftp.cjs` and `oz-code/native.c` |
| `source/main.c` | `ouncecake.cjs`: game picker |

## License

GPLv2, the same as OunceCake (which borrows from Atmosphère). See `LICENSE`.
