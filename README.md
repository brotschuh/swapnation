# SwapNation

**Pocket firmware swap & rescue station for the M-VAVE FM-1**

SwapNation is a small, cheap, stand-alone box that flashes firmware onto an M-VAVE FM-1 pocket synth – no computer, no browser, no app. Put your `.fwsc` firmware packages on an SD card, plug in the FM-1, pick a firmware with three keys and press OK.

It can also rescue an FM-1: restore the 128 factory voices after a sampler firmware has overwritten them, back up and restore the memory of supported firmwares, and power-cycle an FM-1 that got stuck on USB.

<p align="center">
  <img src="images/photo_station_with_fm1.jpg" width="760" alt="SwapNation next to an M-VAVE FM-1">
</p>

<p align="center">▶️ <b><a href="https://youtube.com/shorts/MATKgnu4P5U">Watch the SwapNation intro video on YouTube</a></b></p>

## Features

| Feature | Status |
|---|---|
| Flash any `.fwsc` package from the SD card (stock M-VAVE update protocol) | ✅ tested on hardware |
| Check a package completely before flashing (CRC, header, file list) | ✅ tested on hardware |
| Flash chip check: reads which FM-1 flash chips a package supports and warns before flashing a firmware that only knows the old chip | ✅ tested on hardware |
| Restore the 128 factory voices (from the original V15 package), flashing V15 first if needed | 🧪 beta – same sequence as FM1 Workbench (hardware-tested there) |
| Back up / restore FM-1 data for Felucca-family firmwares (Felucca, SLOOP, …) – SLOOP-editor-compatible JSON | 🧪 beta, simulator-tested |
| Back up / restore for FM1-Open firmwares (Ouroloops, fm1-sampler, …) | 🧪 beta, simulator-tested |
| Switches the FM-1's USB power (VBUS) itself → recovers an FM-1 that hangs on USB, works from a power bank | ✅ tested on hardware |
| Writes only to an FM-1: other M-VAVE devices with the same chip (e.g. SMK-37) are refused | ✅ |
| Detects swapped D+/D- wiring automatically | ✅ |
| Serial-monitor interface for all functions (115200 baud) | ✅ |
| 3D-printable case in three parts, no screws | ✅ |

The station shows what is currently running on the FM-1 and warns before a firmware replaces a different one.

> ⚠️ **Newer FM-1 units use a different flash chip.** Newer FM-1s have a flash chip with ID `0xB36014`, the first units `0x856014`. Firmwares that only know the older chip cannot save on a newer FM-1 (settings are lost at power-off), and later updates through the normal update protocol – which SwapNation uses – often fail. The unit is not bricked, but recovery then needs a download-mode tool. SwapNation reads from each package which chips it supports and warns before flashing an old-chip-only firmware (see [usage](docs/usage.md#flash-chip-old-and-new-fm-1-units)). Help and recovery: [FM-1 rescue page](https://thefirmwarehub.com/tools/rescue/).

> **Firmware files are not included.** Get them from their authors – e.g. via [The Firmware Hub](https://thefirmwarehub.com/) – and copy them to the SD card.

## How it looks inside

<p align="center">
  <img src="images/photo_inside.jpg" width="440" alt="Opened case: lid with display and keys, bottom with Pico, switch board and SD adapter">
  <img src="images/display_splash.png" width="300" alt="SwapNation start screen">
</p>

A Raspberry Pi Pico (RP2040) acts as USB **host** for the FM-1 (via [Pico-PIO-USB](https://github.com/sekigon-gonnoc/Pico-PIO-USB) on two GPIOs). The Pico's own USB port is only used for power and, optionally, the serial monitor. A small transistor board lets the Pico switch the FM-1's 5 V supply.

## Bill of materials

| Qty | Part | Notes |
|---|---|---|
| 1 | Raspberry Pi Pico (RP2040) | pin-compatible clones work, e.g. with USB-C |
| 1 | 0.96" OLED, SSD1306, I2C, 128 × 64 | 4-pin module (approx. 26 × 26 mm); yellow/blue looks best |
| 3 | Tactile switch 12 × 12 mm | body 4 mm high |
| 1 | microSD card + microSD-to-SD adapter | the adapter is used as the card socket, wires soldered to its contacts |
| 1 | USB cable for the FM-1 | cut open, wires soldered to the Pico / switch board |
| 1 | BC327 (PNP) | **not** BC337 – that one is NPN |
| 1 | 2N3904 (NPN) | |
| 4 | Resistors 10 kΩ, 10 kΩ, 1 kΩ, 220 Ω | |
| 1 | Perfboard, 2.54 mm, max. 26.6 × 40 mm | for the switch |
| – | Wire, solder, printed case parts | |

Power comes from any USB power bank or computer via the Pico's USB port.

## Getting started

1. **Build the hardware** – [docs/build-guide.md](docs/build-guide.md) (printing, wiring, VBUS switch, assembly).
2. **Install the firmware** – download `swapnation.uf2` from the [Releases](../../releases), hold BOOTSEL on the Pico, plug it in and copy the file to the `RPI-RP2` drive. Or compile it yourself: [docs/compiling.md](docs/compiling.md).
3. **Prepare the SD card and use it** – [docs/usage.md](docs/usage.md).

Curious how it works? See [docs/how-it-works.md](docs/how-it-works.md).

## Repository layout

```
firmware/swapnation/   Arduino sketch (swapnation.ino, backup.h, oled.h, logo.h)
hardware/case/         print-ready STL files (bottom, lid, button bar)
images/                photos, wiring diagram, VBUS switch schematic and perfboard layout
docs/                  build guide, usage, compiling, technical background
```

## Safety & disclaimer

Flashing firmware always carries some risk. SwapNation uses the FM-1's own update protocol and checks every package before it is written, but you use it **at your own risk**. If an FM-1 ends up in boot mode, the original firmware can be restored with M-VAVE's updater.

SwapNation is an independent community project and is **not affiliated with or endorsed by M-VAVE / Cuvave**. "M-VAVE" and "FM-1" are used only to describe what this device works with.

## Credits

- **Felucca / SLOOP** by [hugelton](https://github.com/hugelton/Felucca) – documented the FM-1 update and editor protocols this project builds on.
- **Ouroloops** by [brotschuh](https://github.com/brotschuh/ouroloops) and the FM1-Open firmware family.
- **[The Firmware Hub](https://thefirmwarehub.com/)** – collects FM-1 firmwares in one place.
- **FM1 Workbench** – reference for the factory voice restore sequence.
- Libraries: [arduino-pico](https://github.com/earlephilhower/arduino-pico) (Earle Philhower), [Adafruit TinyUSB](https://github.com/adafruit/Adafruit_TinyUSB_Arduino), [Pico-PIO-USB](https://github.com/sekigon-gonnoc/Pico-PIO-USB) (sekigon-gonnoc).
- Related project: Adafruit's [FM-1 Firmware Flasher](https://learn.adafruit.com/fm-1-firmware-flasher) (ESP32-P4 based).

## License

© 2026 brotschuh (Oswald Brotschinsky). SwapNation – firmware, case design, images and documentation – is licensed under the
[Creative Commons Attribution-NonCommercial-ShareAlike 4.0 International License](https://creativecommons.org/licenses/by-nc-sa/4.0/) (CC BY-NC-SA 4.0).

You may build, use, share and modify it, as long as you give credit, **do not use it commercially** (e.g. no selling of kits, devices or files) and share your changes under the same license. See [LICENSE.md](LICENSE.md).
