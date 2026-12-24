# Using SwapNation

## Prepare the SD card

- Format a microSD card as **FAT32**.
- Copy your FM-1 firmware packages (`*.fwsc`) to the root folder, or to a folder called `FW` or `Firmwares`. Up to 40 packages are listed, the menu shows the file name without `.fwsc`, so rename the files to something short and readable (max. 20 characters are shown).
- For **Restore voices**, also copy the **original M-VAVE V15 package** (identity `FM-1_015`) to the card. SwapNation finds it by its content, the file name does not matter.
- Backups are written to `/Backups` (created automatically).

Packages are available from their authors, e.g. via [The Firmware Hub](https://thefirmwarehub.com/). SwapNation does not include any firmware.

## Flash chip: old and new FM-1 units

Newer FM-1 units use a flash chip with ID `0xB36014`, the first units `0x856014`. A firmware that only knows the older chip does not write the flash on a newer unit: saves are lost at power-off, and further updates via the normal update protocol (which SwapNation uses) often fail. The FM-1 is not bricked, but getting it back then needs a download-mode tool (e.g. M-Flasher, MvaveFM1Unbricker, FM-1 Transporter).

**What SwapNation checks.** While checking a package, the station reads which flash IDs the firmware knows (Felucca-based firmwares keep them in their encrypted app area). The result is shown with `p <no>` in the serial monitor:

| Result | Meaning | What the station does |
|---|---|---|
| `old + new` | knows both chips (or is an original M-VAVE firmware) | flashes normally |
| `OLD ONLY` | knows only the old chip | confirm screen shows **! First FM-1s only**, then a second confirmation explains the risk |
| `unknown` | no flash ID found in the package | flashes normally – check the firmware's page if unsure |

Some newer firmwares report the FM-1's own flash chip when asked for their identity. If the running firmware does, the status line shows `old` or `new` after the name, and an old-chip-only firmware **cannot** be flashed onto a unit with the new chip. Most firmwares (including the original M-VAVE ones) do not report it – then the station cannot know which chip your FM-1 has.

**Find out which chip your FM-1 has:** use [M-Flasher](https://thefirmwarehub.com/tools/rescue/) – put the FM-1 into download mode, the device info shows the JEDEC ID: `0x856014` = old (Puya), `0xB36014` = new (UC25HQ80). As a rule of thumb, FM-1s sold since autumn 2026 have the new chip.

On [The Firmware Hub](https://thefirmwarehub.com/) the filter "Saves on newer FM-1s" shows which firmwares support the new chip. If something went wrong, see the [FM-1 rescue page](https://thefirmwarehub.com/tools/rescue/).

## Connecting

1. Switch the FM-1 on and plug the station's cable into it.
2. Power the station through the Pico's USB-C port (power bank or computer).

The order does not matter. The station switches the FM-1's USB power on only after it has started, so the FM-1 always enumerates cleanly, even from a power bank.

**FM-1 only.** SwapNation writes only to a device that identifies itself as an FM-1 (`FM-1_…`) or as its update loader (`ota-FM-1_…`). Other M-VAVE devices such as the SMK-37 use the same chip and update protocol – the station shows `Not an FM-1!` and writes nothing. Reading a backup is still possible.

## The display

```
SwapNation   12 FW        <- number of packages on the card
FM-1: FM-1_015            <- what is running on the FM-1 right now
> * BACKUP FM-1 *
  * RESTORE BACKUP *
  * RESTORE VOICES *
  - - - - - - - - - -
  SLOOP-2.8.5
  Ouroloops
  ...
```

Keys: **▲ / ▼** move the selection (hold to repeat), **OK** selects.

If no FM-1 is connected, the second line shows `no FM-1` with the state of the USB lines (useful for troubleshooting, see below).

### Flash a firmware

1. Select the firmware and press **OK**. The package is checked completely first (CRC, header, file list). A damaged or foreign file is rejected.
2. The confirm screen shows the package name, its identity (`new: …`) and the firmware currently running (`now: …`).
3. Press **OK** to flash, **▲/▼** to go back.
4. **Do not unplug** while flashing. The FM-1 restarts into its update loader, the package is transferred, the FM-1 restarts again and SwapNation compares the identity it reports with the package.

When you go from a sampler/open firmware back to a stock firmware (V15/V16, Baud Girl), the FM-1 may stay silent because its factory voices were overwritten. The station tells you so and suggests **Restore voices**.

### Restore voices

Writes the 128 factory voices (4 banks) back to the FM-1. The voices are taken from the original V15 package on the SD card.

- If the FM-1 runs a different firmware, the station **replaces it with the original V15 first** (the confirm screen warns about this), then writes the voices.
- All 4 voice banks are overwritten.

### Back up / restore (beta)

Works with firmwares that offer a backup protocol:

- **Felucca family** (Felucca, SLOOP, …): the backup file is the same JSON format as the SLOOP web editor uses (`sloop-backup`), so it can also be opened there.
- **FM1-Open family** (Ouroloops, fm1-sampler, …): saves the working project, the 4 voice banks and the sample bank (`fm1open-backup`).

**BACKUP FM-1** writes a new file to `/Backups`, named after the firmware with a running number (e.g. `SLOOP-2.8.5-001.json`). **RESTORE BACKUP** lists the files on the card (sorted alphabetically). Pick one, confirm, and the data is written back. Stop playback on the FM-1 first. A backup can only be restored to the same firmware (Felucca family: same firmware name, e.g. SLOOP; FM1-Open: same identity) – otherwise the station tells you which firmware to flash first. With FM1-Open firmwares the restored project is loaded into working memory: save it on the FM-1 afterwards.

## Serial monitor

Connect the station to a computer, open a serial monitor at **115200 baud** with line ending **Newline** (e.g. the Arduino IDE's Serial Monitor).

| Command | Function |
|---|---|
| `l` | list the firmware packages on the SD card |
| `i` | ask the FM-1 which firmware is running (and its flash chip, if reported); shows the station status |
| `p <no>` | check package no. completely, incl. supported flash chips (writes nothing) |
| `f <no>` | prepare package no. for flashing – then `yes` to start |
| `v` | restore the factory voices – then `yes` |
| `b` | back up the FM-1 to `/Backups` |
| `r` | list the backups |
| `r <no>` | restore backup no. – then `yes` |
| `u` | switch the FM-1's power off and on (USB reset) |

Anything other than `yes` after a prepared command cancels it.

## Troubleshooting

| Display / symptom | Meaning | What to do |
|---|---|---|
| `No SD card!` | card missing or not readable | insert a FAT32 card, check the wiring |
| `(no .fwsc files)` | no packages found | copy packages to `/`, `/FW` or `/Firmwares` |
| `no FM-1 D+16 00` | no device on the USB lines | switch the FM-1 on, check the cable. After 5 s the station power-cycles the FM-1 once by itself |
| `no FM-1 D+16 10` | FM-1 visible on D+ but not enumerating | the station power-cycles it up to two times automatically |
| `no FM-1 D+16 01` | FM-1 visible on the other line (D+/D- swapped) | the station restarts once with the lines swapped |
| `Replug FM-1 cable!` | FM-1 still not responding after the automatic power cycles | unplug and replug the cable, or type `u` in the serial monitor |
| `Not an FM-1!` | another device (e.g. SMK-37) is connected | SwapNation only works with the FM-1, nothing was written |
| `restarted after hang` | the watchdog restarted the station | usually harmless. If it keeps happening, check the USB wiring |
| `Package damaged or not an FM-1 package.` | the package failed the check | download it again |
| FM-1 silent after flashing a stock firmware | the factory voices were overwritten by a sampler firmware | use **RESTORE VOICES** |

The station watches the USB lines itself: if the FM-1 appears on the other data line (D+/D- swapped), it restarts once with the lines swapped (`S` appears in the status line).

If an FM-1 ever stays in boot mode, the original firmware can be restored with M-VAVE's own updater.
