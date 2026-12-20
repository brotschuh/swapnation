# How it works

## Hardware

The Raspberry Pi Pico acts as a **USB host** for the FM-1. The RP2040 has only one USB controller, and that one is used for the Pico's own USB-C port (power and serial monitor). The second USB port is created in software with [Pico-PIO-USB](https://github.com/sekigon-gonnoc/Pico-PIO-USB) on GP16/GP17, running TinyUSB's host stack. The FM-1 shows up as a USB-MIDI device, and all communication is SysEx.

The FM-1's 5 V supply runs through a small high-side switch (BC327 + 2N3904) controlled by GP14. The FM-1 has its own battery and keeps running when the station restarts. In that case, or when it gets power at the same moment the station boots, its USB port can hang. Switching VBUS off for 1.2 s and on again behaves like unplugging the cable and always gives a clean enumeration.

## Flashing: M-VAVE's update protocol

SwapNation uses the same update protocol as M-VAVE's own updater (documented in the Felucca/SLOOP project, `tools/fm1_install.py`):

1. The running firmware receives `F0 22 24 35 7F F7`, reads parts of the package from the station and starts its update loader.
2. The FM-1 re-enumerates as `ota-…` (update loader), receives `F0 22 24 35 7F F7` again, then requests the whole package block by block and writes it to flash.
3. The FM-1 restarts. SwapNation asks for its identity (command 17) and compares it with the identity stored in the package.

The FM-1 asks for data (command `0x30`, frames `F0 00 59 …`, 7-bit packed). The station only answers. It never writes anything by itself. The loader does not request the data in order, so the station serves random-access reads from the SD card.

### Package check

A `.fwsc` package is a JieLi firmware image with a 20-block marker structure (one marker byte at the end of each of the first 20 blocks of 48 bytes). Together, the marker bytes form the identity, e.g. `FM-1_015`. Before flashing, SwapNation reads the complete package and checks the header (JieLi obfuscation, 64 bytes), the file list and the CRC-16 of every entry. A damaged download is rejected before the FM-1 is touched.

### Flash chip check

FM-1s sold since autumn 2026 use a UC25HQ80 flash (JEDEC ID `0xB36014`) instead of the Puya P25Q80 (`0x856014`). Firmwares that only accept the Puya ID keep saves in RAM and their update loader refuses to install on the newer units.

The flash image's app area (from flash address `0x4000`) is encrypted in 32-byte blocks with the chip key `0x980F` XOR (address − `0x4000`) / 4, using the same CRC-16 keystream as the rest of the package. Felucca-based firmwares store the accepted JEDEC IDs there as 32-bit constants. During the package check the station decrypts the app area on the fly and looks for `0x00856014` and `0x00B36014`. Original M-VAVE packages (`FM-1_015`, `FM-1_016`, `FM-1_102`) are treated as supporting both chips.

Some firmwares append the JEDEC ID they read at boot to the 27-byte identity reply (command 17, bytes 24–26). If present, the station compares it with the package and refuses a firmware that does not support the unit's chip.

## Restoring the factory voices

The original firmware reads its 128 voices from a separate flash area. Sampler/open firmwares (e.g. Ouroloops) use that area for their own data. After switching back, V15/V16 and Baud Girl stay silent.

The voices are stored, obfuscated, in the original V15 package (entry `USR`, type 50, 16 384 bytes of voice data). SwapNation decodes them on the fly and writes them like the FM1 Workbench does:

- per bank (4 × 4096 bytes): command 33 `[5, 0, bank>>8, 0, 0]`
- then 8 × command 34 `[5, lo, hi, 0, 0, 0, 2, 0]` + 512 bytes
- the FM-1 acknowledges every step with command 0 / data `{0}`.

This only works while V15 is running, so the station flashes V15 first if necessary.

## Backups

Two firmware families offer a protocol to read and write their memory over SysEx:

**Felucca family** (Felucca, SLOOP, …) – frames `F0 7D 46 4C <cmd> <args> F7` ("FL").
Commands 1 INFO, 34 BK_LIST, 35 BK_GET, 36 BK_PUT. Samples are restored with 11–14 (SMP_BEGIN, SMP_WRITE, SMP_END, SMP_ERASE). Numbers are sent as u35 (5 × 7 bits), data as "pack7". The backup file uses the SLOOP web editor's format (`sloop-backup`, JSON with base64 and CRC-32 per object).

**FM1-Open family** (Ouroloops, fm1-sampler, …) – frames `F0 7D 46 4D 02 <cmd> <token> <bit-stream data> <checksum> F7` ("FM"). Replies carry `cmd | 64` and a status byte. Commands 1/2 read a file, 3/4/5 write a file, 6 cancel, 11/15 read samples, 12–14/16 write samples. The backup (`fm1open-backup`) contains the working project, the 4 voice banks and the sample bank.

## Robustness

- **D+/D- detection:** a connected full-speed device pulls D+ high. The station reads the real pad levels of GP16/GP17, finds the line with the pull-up and, if needed, restarts once with the lines swapped. The choice is stored in a watchdog scratch register so that it survives the restart.
- **USB watchdog:** while no FM-1 is enumerated, the lines are evaluated every 2.5 s. A visible but silent FM-1 is power-cycled up to twice. With nothing visible, the FM-1 is power-cycled once after 5 s.
- **System watchdog:** if core 1 hangs for more than 8 s, the Pico restarts and shows where it was.
- The identity query blocks the keys for up to 1.5 s, so it is retried at most 3 times per enumeration.
