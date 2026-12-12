# Touhou 10 (Mountain of Faith) native PS Vita port (th10-vita-native)

An unofficial port of 東方風神録 ～ Mountain of Faith. to the PS Vita. It runs the same game logic as the PSP port
([th10-psp-native](https://github.com/kan8223-dotcom/th10-psp-native)) and draws with the Vita's GPU (GXM) directly.

**No original game data is included.** You need the files of your own copy of the original game (Windows, version 1.00a).

日本語: [README.md](README.md)

## Features

- **No extra runtime.** GXM is used directly, without an OpenGL ES layer. The compiled shaders are inside the VPK.
- **Copy and start.** Copy `th10.dat` and `thbgm.dat` from the original game's folder. Nothing is renamed or converted.
- **A font is included.** The VPK carries a text table made from Noto Sans CJK JP (SIL OFL 1.1), so no font has to be supplied. If you want the original look, you may add the `msgothic.ttc` of your own Windows.
- **The game runs at the original speed.** The game logic always runs 60 times a second. When drawing is late, that one picture is skipped.
- **Stock clocks.** CPU 333 MHz / GPU 222 MHz (set at start-up). No overclocking plugin is needed.

## Requirements

- A PS Vita with custom firmware (HENkaku / Ensō) and VitaShell
- The original game: 東方風神録 ～ Mountain of Faith. 1.00a (Windows)

## Installation

1. Install `th10-vita-native.vpk` with VitaShell.
2. Copy these files from the original game's folder to `ux0:data/touhou/TH10V0000/` (create the folder if it is missing; starting the game once creates it).

   | File | |
   |---|---|
   | `th10.dat` | required |
   | `thbgm.dat` | required (music) |
   | `th10.exe` | optional (icon) |

3. Start the game. If a file is missing, its name is shown on the screen (START exits).

With `th10.exe` present, the first start takes the icon out of that exe (32×32, enlarged 4× without smoothing) and writes it as the LiveArea icon. The exe is read for nothing else, and the game runs without it (the neutral icon of the VPK stays).

Settings and scores are saved in `ux0:data/touhou/TH10V0000/save/jp/`, replays in `ux0:data/touhou/TH10V0000/save/jp/replay/`.

### Optional: MS Gothic

Copy `C:\Windows\Fonts\msgothic.ttc` from your Windows to `ux0:data/touhou/TH10V0000/`. At the next start the Vita makes the text table (`th10_font32.bin`, in the same folder) from it, and the text looks like the original (under a second on the device).

- An existing `th10_font32.bin` is not made again.
- To return to the bundled Noto table, delete both `msgothic.ttc` and `th10_font32.bin`.
- `msgothic.ttc` and the `th10_font32.bin` made from it are for your own use. Do not redistribute them.

The scripts in [tools/fonts/](tools/fonts/) make the table on a PC. The table made on the Vita has the same bytes as the one from `make_font_msgothic.py` (Pillow 12.1.1).

## Controls

| Button | Action |
|---|---|
| D-pad / left stick | move |
| × | shot / confirm |
| ○ | bomb / cancel |
| □ / L / R | focus |
| △ | skip dialogue |
| START | pause |

The 640×480 picture is stretched to 960×544. The screen mode in the game's options switches to 4:3.

## Speed on the device

Measured on a PS Vita (CPU 333 MHz / GPU 222 MHz) on Lunatic, 2026-12-12 and 13.

| Measured | Result |
|---|---|
| The game's internal slowdown counter over a whole Lunatic run, stage 1 to the ending | 0.27% |
| Pictures skipped during one Lunatic replay (stages 1-6, 82,669 frames) | 71 (0.086%) |

The 71 skipped pictures by stage: 1, 0, 5, 12, 10, 43. The port does not always draw 60 pictures a second: pictures are skipped where bullets and items are very many (most of all at the end of stage 6).

### Where the picture is lightened

For the heavy scenes, three things are drawn in a smaller amount by default. **The game's progress, hit detection, score and replays are not affected** (checked on a PC: with two Lunatic replays the game state of 84,000 frames is the same as without the reduction). To get the original look, put a text file with the name and content below into `ux0:data/touhou/TH10V0000/`.

| Reduced | File | Content |
|---|---|---|
| Effects of cancelled bullets and lasers (thinned only when very many appear) | `vita-cancel-thin.txt` | `0 0` |
| Additive overdraw (part of it is left out only when it covers a large area) | `vita-fill-budget.txt` | `0 1` |
| Small faith items (past 400 alive every second one is drawn) | `vita-item-thin.txt` | `0` |

## Building

[VitaSDK](https://vitasdk.org/) with its standard packages (libvita2d and zlib) is needed.

```sh
export VITASDK=/path/to/vitasdk
cmake -S vita -B build
cmake --build build
```

This makes `build/th10-vita-native.vpk`. The build uses no original game data. The shaders are packaged as compiled programs (.gxp); their sources (.cg) are next to them ([SHADERS.md](vita/shared-snapshot/touhou-modern-vita/SHADERS.md)).

## Credits and licences

- This port: **MIT** ([LICENSE](LICENSE)).
- Game engine: based on the reimplementation [YomotsuHisami/th10](https://github.com/YomotsuHisami/th10) (MIT).
- Path: YomotsuHisami/th10 → [kan8223-dotcom/th10-psp-native](https://github.com/kan8223-dotcom/th10-psp-native) → this Vita port.
- `vita/shared-snapshot/touhou-modern-vita/` (the common Vita layer: GXM drawing, audio output): MIT.
- The bundled text table is made from Noto Sans CJK JP, SIL Open Font License 1.1 ([licenses/NotoSansJP/](licenses/NotoSansJP/)).
- Saekaze — the native Switch ports ([saekaze/touhou-switch](https://github.com/saekaze/touhou-switch)), which started this series of ports.
- Libraries built in and their licences: [THIRD_PARTY.md](THIRD_PARTY.md).
- Port: kan82, OpenAI Codex, Anthropic Claude.

This software uses the FreeType Project font engine.

## Disclaimer

- 東方風神録 is © 上海アリス幻樂団 (Team Shanghai Alice). This port is unofficial and not affiliated with Team Shanghai Alice.
- The original game's data, executable and music, and MS Gothic, are in neither this repository nor the VPK.
- No warranty. Please do not contact the original author or the upstream projects about this port.
