# Installing and compiling the firmware

## Option A: ready-made UF2 (easiest)

1. Download `swapnation.uf2` from the [Releases](../../../releases) page.
2. Hold the **BOOTSEL** button on the Pico and plug it into your computer. A drive called `RPI-RP2` appears.
3. Copy `swapnation.uf2` onto that drive. The Pico restarts and shows the SwapNation logo.

## Option B: compile with the Arduino IDE

Tested with Arduino IDE 2.3 and arduino-pico 6.5.0.

### 1. Board package and libraries

- **Board package:** in *Preferences → Additional boards manager URLs* add
  `https://github.com/earlephilhower/arduino-pico/releases/download/global/package_rp2040_index.json`,
  then install **Raspberry Pi Pico/RP2040/RP2350** (by Earle F. Philhower, III) in the Boards Manager.
- **Library:** install **Pico PIO USB** (by sekigon-gonnoc) in the Library Manager.
  Adafruit TinyUSB, SD, SPI and Wire come with the board package.

### 2. Enlarge the USB enumeration buffer (required)

The FM-1 has a large USB configuration descriptor. With the default buffer the FM-1 does not enumerate.

1. Find the file `tusb_config_rp2040.h` inside the arduino-pico package. It belongs to the bundled Adafruit TinyUSB library, below
   - Windows: `%LOCALAPPDATA%\Arduino15\packages\rp2040\hardware\rp2040\<version>\`
   - macOS: `~/Library/Arduino15/packages/rp2040/hardware/rp2040/<version>/`
   - Linux: `~/.arduino15/packages/rp2040/hardware/rp2040/<version>/`
2. Change the value of `CFG_TUH_ENUMERATION_BUFSIZE` to **1024**:
   ```c
   #define CFG_TUH_ENUMERATION_BUFSIZE 1024
   ```
3. Save. **Repeat this after every update of the board package** – an update overwrites the file.

### 3. Board settings (Tools menu)

| Setting | Value |
|---|---|
| Board | Raspberry Pi Pico |
| CPU Speed | **120 MHz** (PIO-USB needs a multiple of 12 MHz; 240 MHz also works) |
| USB Stack | **Adafruit TinyUSB** |
| Flash Size | 2MB (no FS) |
| Optimize | Small (-Os) (standard) |

Leave the other settings at their defaults.

### 4. Compile and upload

Open `firmware/swapnation/swapnation.ino` (the folder must be called `swapnation`) and press **Upload**.

If the upload stops at "Resetting COM…" or the port does not show up: hold **BOOTSEL** while plugging in the Pico and upload again – the IDE then writes to the `RPI-RP2` drive.

To create a UF2 file yourself: *Sketch → Export Compiled Binary*. The `.uf2` file appears in the `build` folder inside the sketch folder.

## Notes for developers

- Everything (USB host, SD card, UI, serial monitor) runs on **core 1**. Core 0 only handles the Pico's own USB (serial monitor / upload reset).
- A watchdog (8 s) restarts the station if core 1 hangs. The last state is kept in the watchdog scratch registers and shown after the restart.
- The firmware reads the USB data lines through the pad input (`INFROMPAD`), because `gpio_get()` returns inverted values on pins used by PIO-USB.
