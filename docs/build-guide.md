# Build guide

This guide covers printing the case, wiring the electronics, building the VBUS switch and putting everything together. Allow an evening for soldering and assembly.

## 1. Print the case

The case has three parts, no screws. The STL files are in [`hardware/case`](../hardware/case) and already in print orientation – load and print, **no supports needed**.

| File | Part | Notes |
|---|---|---|
| `swapnation_bottom.stl` | bottom part | holds the Pico, SD adapter, switch board and cable strain relief |
| `swapnation_lid.stl` | lid | printed upside down: lettering, key symbols and flex keys lie on the bed |
| `swapnation_button_bar.stl` | button retaining bar | clips over the three switches inside the lid |

Any FDM printer will do (the prototype was printed on an Anet A6 with a 0.4 mm nozzle and 0.2 mm layers), supports off. All overhangs have a 45° chamfer underneath. PLA works; PETG is more forgiving for the snap hooks and the flex keys.

The SD slot is printed with thin support webs (0.6 mm). Break them out before assembly.

<p align="center">
  <img src="../images/photo_printed_parts.jpg" width="440" alt="Printed parts">
</p>

## 2. Wiring

![Wiring](../images/wiring.svg)

| From | To Pico | Pico pin |
|---|---|---|
| OLED SDA / SCL | GP4 / GP5 | 6 / 7 |
| OLED VCC / GND | 3V3(OUT) / GND | 36 / 38 |
| Key UP / DOWN / OK | GP10 / GP11 / GP12 | 14 / 15 / 16 |
| Keys, common leg | GND | 18 |
| SD CS / DI (MOSI) / SCK / DO (MISO) | GP21 / GP19 / GP18 / GP20 | 27 / 25 / 24 / 26 |
| SD VCC / GND | 3V3(OUT) / GND | 36 / 23 |
| FM-1 cable D+ / D- | GP16 / GP17 | 21 / 22 |
| FM-1 cable GND | GND | 23 |
| FM-1 cable +5 V (red) | **switch board output**, not the Pico | – |
| Switch board VBUS in / control / GND | VBUS / GP14 / GND | 40 / 19 / 18 |

Notes:

- **D+ and D- may be swapped** – the firmware notices on which line the FM-1 shows up and restarts once with the lines swapped.
- Any GND pin of the Pico can be used; they are all connected.
- The keys use the Pico's internal pull-ups. A key connects its GPIO to GND when pressed.
- **SD card socket:** a microSD-to-SD adapter with wires soldered directly to its gold contacts makes a flat, cheap socket. SD contacts in SPI mode: 1 CS, 2 DI, 3 GND, 4 VCC, 5 SCK, 6 GND, 7 DO, 8 and 9 unused – check an SD card pinout drawing before soldering. Use 3.3 V only.
- Leave enough wire length between lid and bottom (approx. 8–10 cm) so that the lid can lie next to the bottom part when the case is open.

## 3. VBUS switch

The FM-1 has its own battery. If it gets USB power at the same moment the station boots (typical with a power bank), its USB port can hang until the cable is unplugged. The switch board lets the Pico switch the FM-1's 5 V on only when the station is ready, and power-cycle the FM-1 whenever it hangs.

![VBUS switch schematic](../images/vbus_switch_schematic.svg)

- **Q1 BC327 (PNP)** switches the 5 V (emitter at the Pico's VBUS, collector to the red wire of the FM-1 cable).
- **Q2 2N3904 (NPN)** is driven by GP14 and pulls Q1's base low through R2.
- **R1 10 kΩ** keeps Q1 off, **R4 10 kΩ** keeps Q2 off while the Pico boots.
- GP14 **HIGH = FM-1 powered**.

An example perfboard layout (12 × 12 holes). The board in the case may be up to **26.6 × 40 mm** and sits on four pads with 2.5 mm clearance underneath.

![Perfboard layout](../images/vbus_switch_perfboard.png)

> ⚠️ **BC327 vs. BC337:** they look identical, but the BC337 is NPN. With a BC337 in the Q1 position the logic is inverted (FM-1 powered only during a power cycle). Check the marking before soldering.

### Test before connecting the FM-1

1. Upload the firmware (see [compiling.md](compiling.md) or use the `.uf2` release) with the FM-1 cable **not** plugged into the FM-1.
2. Check there is no short between VBUS and GND.
3. Measure between the red wire and GND: approx. **4.5 V** (slightly below VBUS because of the transistor).
4. Open the serial monitor (115200 baud) and type `u`: the voltage should drop to **0 V for about 1.2 s** and come back.

## 4. Assembly

<p align="center">
  <img src="../images/photo_bottom_electronics.jpg" width="420" alt="Electronics in the bottom part">
  <img src="../images/photo_inside.jpg" width="420" alt="Opened case">
</p>

**Bottom part**

1. **Pico:** insert the USB-C socket into its opening in the back wall first, then press the board down along its guide until the snap hook clicks over it.
2. **SD adapter:** after breaking out the support webs, insert it at an angle under the fixed nose first, then press it down until the snap hook holds it. The microSD card can be swapped from outside.
3. **Switch board:** slide it along the shared guide next to the Pico and press it down until its snap hook clicks.
4. **FM-1 cable:** lay the cable around the round post, between the guide walls, and lead it out through the outlet in the back wall. The outlet is open at the top, a tongue on the lid closes it.

**Lid**

5. **Display:** press the OLED module onto the pins inside the lid, glass towards the window, until the two snap arms hold it.
6. **Keys:** place the three 12 × 12 switches into their pockets (plunger towards the flex keys), then clip the button bar over them. Its arms hook into the notches at both ends of the switch block.

**Close the case**

7. Place the lid on the bottom part (the collar centres it) and press it down until the four snap beads – left, right, front and back – click in.
8. To open: lift the lid with a fingernail at the grip edge at the front.

## 5. First start

Plug a power bank or computer into the Pico's USB-C port. The display shows the SwapNation logo, then the firmware menu. Continue with [usage.md](usage.md).

