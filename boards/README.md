# Board targets

ESP-KVM is built per board (separate binaries), not as one universal image: the
ESP32-P4 rev <3.0 and >=3.0 families are mutually exclusive build targets, and
the fps-relevant H.264 RGB path is a compile-time choice tied to the minimum chip
revision.

## boards.json

The release publishes this list for the browser flasher. Each entry has an
`id` (the build matrix id), a `label`, an `image` (a photo in `docs/`, or none),
`untested` for a board nobody has run the image on yet, `unmeasured` for one
that runs but has no frame rate on its page yet, and an optional `note`
the flasher shows in place of its general text for an untested board (the
JetKVM Mini's says to back up the flash first).

`untested` and `unmeasured` also go into the board's update manifest as `ask`, and the console then asks its owner for a report. Take the mark off when a report comes in, and the next release stops asking.

## Waveshare ESP32-P4-ETH (chip rev v1.3, 32 MB flash) - default

The default build:

```
idf.py build
idf.py -p /dev/ttyACM0 flash
```

Config: `sdkconfig.defaults` + `partitions.csv` (32 MB, `storage` and `rescue`
both 4 MB). Chip target rev <3.0.

## Waveshare ESP32-P4-WIFI6 (chip rev v1.3, 32 MB flash)

The WiFi-only SKU uses its onboard ESP32-C6 over SDIO and opens its own setup
hotspot on a fresh ESP-KVM install:

```
idf.py -B build.waveshare_wifi6 \
  -D SDKCONFIG=build.waveshare_wifi6/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/waveshare_p4_wifi6.defaults" \
  build

idf.py -B build.waveshare_wifi6 -p /dev/ttyACM0 flash
```

Config deltas: Ethernet disabled, WiFi/esp-hosted enabled on the documented
Function-EV-compatible SDIO pins, microSD power-gated by GPIO45, and the UART
console retained for the onboard CH343 bridge. The separate four-pin USB port
is the target-facing HID connection. The expansion-header layout was checked
against the physical board.

## Espressif ESP32-P4 Function EV Board (chip rev v3.2 here, 16 MB flash)

Earlier units of this board carry a rev 1.x chip. Their image is
`boards/funcev_p4.defaults` + `boards/funcev_p4_rev1.defaults` (id `funcev-rev1`);
it sends the log to UART0 and to USB Serial/JTAG, since board v1.4 debugs through
a USB-to-UART and v1.5 through Serial/JTAG. Not run on one yet.

An overlay on the common defaults, built into a separate directory so it never
clobbers the default build:

```
idf.py -B build.funcev \
  -D SDKCONFIG=build.funcev/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/funcev_p4.defaults" \
  build

idf.py -B build.funcev -p /dev/ttyACM0 flash
```

Config deltas (in `boards/funcev_p4.defaults`): chip target rev >=3.0
(`REV_MIN_300`, which unlocks the esp_h264 RGB-direct path), 16 MB flash with
`partitions_16mb.csv` (`storage` is 3.875 MB), the microSD power-gate
disabled, and `CONFIG_KVM_WIFI=y` - this board carries an onboard ESP32-C6, so
WiFi (station, access point, and the rescue hotspot) is compiled in via
esp_wifi_remote + esp-hosted over SDIO. The Waveshare board has no radio and
leaves it off. The I2C, microSD and Ethernet management pins (IP101: MDC/MDIO/refclk/
reset/addr) match the Waveshare reference and are inherited. The RMII data pins
and the BOOT button GPIO should be taken from the board schematic and set in the
overlay if a given board differs.

## Other boards

These targets were configured from datasheets and schematics, not on a board of my own. Which of them owners have run, and which nobody has yet, is in the board table in the main README and in `untested` in boards.json. Pins marked `CONFIRM` in an overlay are still a guess from the reference design.

### Waveshare ESP32-P4-NANO (rev 1.x or 3.x, 16 MB flash)

```
idf.py -B build.nano \
  -D SDKCONFIG=build.nano/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/nano_p4.defaults" \
  build

idf.py -B build.nano -p /dev/ttyACM0 flash
```

Its C6 SDIO and IP101 Ethernet management pins are documented and match the
reference, so those are wired; see `boards/nano_p4.defaults` for the `CONFIRM`
items.

### Guition ESP32-P4-M3-Dev / JC-ESP32P4-M3 (rev 1.x or 3.x, 16 MB flash)

```
idf.py -B build.guition \
  -D SDKCONFIG=build.guition/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/guition_p4.defaults" \
  build

idf.py -B build.guition -p /dev/ttyACM0 flash
```

A display board - the MIPI-DSI touch panel is unused by the KVM. It has two USB-C
ports; the target must be on the OTG-HS one. Being Guition's own design (not a
Waveshare layout), its undocumented data pins are less certain than the NANO's;
see `boards/guition_p4.defaults`.

### Waveshare ESP32-P4-Module-DEV-KIT (rev 1.x or 3.x, an image for each; 16 MB flash)

```
idf.py -B build.moduledevkit \
  -D SDKCONFIG=build.moduledevkit/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/moduledevkit_p4.defaults" \
  build

idf.py -B build.moduledevkit -p /dev/ttyACM0 flash
```

The WIFI6-DEV-KIT's arrangement on a module: P4, ESP32-C6 and 16 MB of flash
under one shield, 32 MB PSRAM in the package, on a carrier with 100M Ethernet
(IP101GRI, PoE through an add-on), a microSD slot, four USB-A sockets and a 2x20
header. Read off the vendor schematic; the only delta that is not inherited is
the 16 MB flash table. The -A / -B / -C kits are the same board with a different
DSI screen in the box.

Two things about it are worth knowing before wiring:

- **The CSI connector is the 15-pin Raspberry Pi one** - two lanes, 3.3 V, I2C
  and the two camera control lines in the standard order - so the ribbon that
  comes with a C790 fits without an adapter. The control lines go nowhere but a
  pull-up, hence `CONFIG_KVM_TC358743_RST_GPIO=-1`.
- **The USB OTG-HS runs through a mux.** A jumper sends it either straight to
  one Type-A socket (what the KVM needs) or into a CH334F hub for three host
  ports. That socket drives its own VBUS, so the lead to the target has to be an
  A-to-A cable with the 5 V wire cut.

No `-rev3` twin is published yet - see the note in the overlay if a rev 3.x unit
turns up.

### DFRobot FireBeetle 2 ESP32-P4 / AI Kit (chip rev v1.0, 16 MB flash)

```
idf.py -B build.firebeetle \
  -D SDKCONFIG=build.firebeetle/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/firebeetle2_p4.defaults" \
  build

idf.py -B build.firebeetle -p /dev/ttyACM0 flash
```

60 x 25 mm, 32 MB PSRAM, 16 MB flash, an ESP32-C6-MINI-1 and no Ethernet at all,
so it runs like the ESP32-P4-WIFI6: setup hotspot first, then a station. Its
pins were read from the vendor schematic and checked against Espressif's Arduino
variant for the board (`variants/dfrobot_firebeetle2_esp32p4`), which agrees:
C6 SDIO on 18/19/14-17 with reset 54, microSD on the usual six with an active-low
power gate on 45, I2C on 7/8, BOOT on 35.

Three things that are specific to it:

- **Two USB-C ports, and they are not interchangeable.** The one by the RST
  button is USB1_P/N - the P4's GPIO 25/24, its USB-serial-JTAG: power, flashing
  and the log. The other is USB0_P/N, the OTG-HS, and that is the target's.
- **The console goes over USB-serial-JTAG**, because there is no bridge chip on
  the board. Set to UART, the log would come out on header pins nobody has
  wired and the device would look like it hung at boot (#42).
- **The CSI connector is the 15-pin Raspberry Pi one**, so the C790 ribbon fits;
  its two camera control lines are pull-ups only, so `TC358743_RST_GPIO=-1`.

### Espressif ESP32-P4X-C5-Function-EV-Board (chip rev 3.x, 16 MB flash)

```
idf.py -B build.funcev_c5 \
  -D SDKCONFIG=build.funcev_c5/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/funcev_p4.defaults;boards/funcev_c5_p4.defaults" \
  build
```

The Function EV with an ESP32-C5-MINI-1 where the C6 was. esp-hosted's preset
for this very board puts the C5 on the C6's pins (CLK 18, CMD 19, D0-D3 14-17,
reset 54), so the overlay only swaps the co-processor profile. Taken from
Espressif's user guide and the preset; not run on one yet.

### Waveshare ESP32-P4-WIFI6-DB (chip rev 3.x, 32 MB flash)

```
idf.py -B build.waveshare_wifi6_db \
  -D SDKCONFIG=build.waveshare_wifi6_db/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/waveshare_p4_wifi6.defaults;boards/waveshare_p4_wifi6_db.defaults" \
  build
```

The ESP32-P4-WIFI6 with a C5 instead of the C6 and an ESP32-P4NRW32X. The pin
table on Waveshare's documentation page matches the WIFI6 apart from the
co-processor, so the overlay sets rev 3.x and the C5 profile and keeps the
WIFI6's SDIO pull-ups; its schematic, published since, agrees. One difference:
the camera connector is the 22-pin 0.5 mm kind: use the C790's 22-pin ribbon.
Tested on hardware: Wi-Fi, a 1080p30 picture from a C792, keyboard and mouse.

### Waveshare ESP32-P4-WIFI6-DB-POE-ETH (chip rev 3.x, 32 MB flash)

```
idf.py -B build.poe_db \
  -D SDKCONFIG=build.poe_db/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/poe_p4.defaults;boards/poe_p4_rev3.defaults;boards/poe_db_p4.defaults" \
  build
```

The PoE board with a C5 instead of the C6 and an ESP32-P4NRW32X. Its schematic
has the PoE board's Ethernet, microSD, USB-A and 40-pin header on the same
pins, and the C5 wired like the WIFI6-DB's, so the overlay goes on top of the
PoE board's rev 3.x image and only swaps the co-processor. The camera connector
is the 22-pin 0.5 mm kind: use the C790's 22-pin ribbon. Not run on one yet.

### Waveshare ESP32-P4-NANO-WIFI6-DB (chip rev 3.x, 16 MB flash)

```
idf.py -B build.nanodb \
  -D SDKCONFIG=build.nanodb/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/nano_wifi6_db_p4.defaults" \
  build

idf.py -B build.nanodb -p /dev/ttyACM0 flash
```

The NANO with a dual-band **ESP32-C5** where the C6 used to be, on an external
antenna. Everything the KVM touches is the family layout, and Waveshare publish
the whole pin map on the board's documentation page, so this overlay is read off
a table rather than a netlist. The CSI connector is the 15-pin Raspberry Pi one,
so a C790 ribbon fits.

Two things make it different from every other target here:

- **It is rev 3.x silicon and only that.** The board carries an
  ESP32-P4NRW32**X**, and the X parts are what Espressif's rev 3.x guide lists.
  So there is no pre-3.0 twin: this image declares min rev 3.0, and the older
  family's image would be refused by the bootloader.
- **The co-processor is a C5,** so the esp-hosted profile is
  `ESP_HOSTED_P4X_C5_DEV_BOARD_FUNC_BOARD` - the one whose pins are CLK 18,
  CMD 19, D0-D3 14-17 and reset 54, which is what this board wires. The plain
  Function-EV preset moves CLK and CMD elsewhere when the co-processor is a C5.
  Dual-band means this is the first board here that can sit on a 5 GHz network,
  and none of it has been powered up yet.

Two `CONFIRM` items, both in the overlay: whether the Type-C reaches UART0
through a bridge (as on the NANO) or is the P4's own USB-serial-JTAG, and the
C5's own firmware version. Waveshare has not published a schematic for this SKU.
Its two 2x13 headers are drawn from Waveshare's pinout picture. The left one is
the NANO's pin for pin; the right one differs only where the NANO has its C6 -
three pins are the C5's serial and boot lines, and two are USBD_P and USBD_N,
the P4's high-speed USB. So the target can be wired from the header.

### VIEWE ESP32-P4-Pi (chip rev 1.3, 16 MB flash)

```
idf.py -B build.viewe \
  -D SDKCONFIG=build.viewe/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/viewe_p4_pi.defaults" \
  build

idf.py -B build.viewe -p /dev/ttyACM0 flash
```

A Raspberry-Pi-shaped carrier for VIEWE's own ESP32-P4-Core module (P4, C6 and
16 MB flash under one shield). IP101GRI Ethernet, microSD, a 15-pin camera FPC,
a 40-pin header, and audio and an IMU the KVM does not use. Both schematics are
published, carrier and module, so every pin here is read off a netlist - down to
the C6's SDIO wiring, which on the other module boards had to be inferred. All
of it lands on the firmware defaults: Ethernet on 28-31/34/35/49-52 with PHY
address 1, microSD on 43/44/39-42 with an active-low gate on 45, I2C on 7/8,
BOOT on 35, C6 SDIO on 18/19/14-17 with enable on 54.

Three things specific to it:

- **Three USB ports.** Two Type-C: the one marked UART is a CH340C for power,
  flashing and the log; the other is the OTG-HS and that is the target's, so the
  lead is C-to-A. The Type-A socket is the full-speed port as a host and the KVM
  does not use it.
- **PoE is half wired.** The RJ45's centre taps come out on a 4-pin header for
  an external module, but there is no pin to feed the board's 5 V back in - that
  has to go to the expansion header.
- **The 40-pin header is the Waveshare PoE header, pin for pin**, which is now
  three boards with the same layout. VIEWE's schematic numbers the connector
  mirrored; their pinout picture and the silkscreen agree with everyone else.
  One pin to avoid: GPIO 6, on pin 16, is tied to the C6's IO2 inside the
  module.

No `-rev3` twin: the module's lid reads ESP32P4NRW32, without the X.

### SparkFun IoT RedBoard ESP32-P4, PoE and Wi-Fi (chip rev 3.x, 16 MB flash)

```
idf.py -B build.sparkfun_poe \
  -D SDKCONFIG=build.sparkfun_poe/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/sparkfun_redboard_p4.defaults;boards/sparkfun_redboard_p4_poe.defaults" \
  build
```

For the Wi-Fi model, `sparkfun_redboard_p4_wifi.defaults` in place of the PoE
one. An Arduino Uno-shaped board with an ESP32-P4NRW32X, 32 MB PSRAM, a 22-pin
camera FPC in the Pi 5 order (the C790's 22-pin ribbon fits), microSD and the
OTG-HS on its own Type-C. Every pin is read off SparkFun's KiCad files. Two
things differ from other boards:

- **The PoE model's PHY has no clock.** The P4 makes the 50 MHz on GPIO 23 and
  the board loops it back to GPIO 32. `KVM_ETH_RMII_CLK_OUT_GPIO` says so. The
  rest of the RMII pins are its own too: MDC 22, MDIO 21, reset 20, PHY
  address 0.
- **The Wi-Fi model's C5 enable is inverted.** It goes through a transistor
  from GPIO 20, so high holds the C5 in reset. esp-hosted only drives an
  active-low reset, so its reset pin is -1 and `KVM_WIFI_CP_RESET_HIGH_GPIO`
  pulses GPIO 20 instead. The C5 is on SDIO CLK 16, CMD 17, D0 15, D1 14,
  D2 19, D3 18.

Capture I2C is 26/27, shared with the Qwiic port. The console is the chip's own
USB-Serial-JTAG on the Type-C marked Serial/JTAG.

### Waveshare ESP32-P4-WIFI6-Touch-LCD-7B and -4B (display boards)

```
idf.py -B build.touch7b \
  -D SDKCONFIG=build.touch7b/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/waveshare_p4_wifi6.defaults;boards/waveshare_touch_lcd_7b.defaults" \
  build
```

The 7B is the WIFI6 with a 7" screen: the same C6 on SDIO 14-19
(reset 54), microSD on 39-44 with its power on 45, capture I2C on 7/8, 32 MB of
flash, no Ethernet. Its camera connector is the 15-pin 1.0 mm one in the Pi
order, and the P4's high-speed USB is on a Type-A socket with board-driven 5 V,
so the lead to the target is an A-to-A cable with the 5 V wire cut. The shop
and docs name a rev 3.x chip, the product photo a rev 1.x one, so it has a
rev 3.x twin too (`waveshare_touch_lcd_7b_rev3.defaults`, `p4-touch-lcd-7b-rev3`).

The XC (a round 3.4" 800x800 or 4" 720x720) is the 7B's layout again, with a
rev 3.x chip only: `waveshare_p4_wifi6.defaults`, `waveshare_p4_wifi6_rev3.defaults`
and then `waveshare_touch_lcd_xc.defaults`, published as `p4-touch-lcd-xc`.

The X (one board behind the Touch-LCD-7, -8 and -10.1) is the same layout,
rev 3.x only: `waveshare_touch_lcd_x.defaults` on the same stack, published as
`p4-touch-lcd-x`. Its high-speed USB is a Type-C that takes power and does not
give it, so a plain C-to-A cable goes to the target.

The 4B (4", for an 86 wall box) is the Module-DEV-KIT layout:
`moduledevkit_p4.defaults` and then `waveshare_touch_lcd_4b.defaults`, with a
rev 3.x twin (`p4-touch-lcd-4b-rev3`). IP101 on the P4-ETH's pins, but its pairs
go to the pin header for the wall-box base board, not an RJ45, so without a jack
wired there it runs on the C6. 16 MB of flash, the high-speed USB on its own Type-C.

Both are read off Waveshare's schematics and not run on a board yet. The
screens are not used.

## JetKVM Mini and Mini W (ESP32-P4X, rev 3.x; 16 MB flash)

```
idf.py -B build.jetkvm_mini \
  -D SDKCONFIG=build.jetkvm_mini/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/jetkvm_mini.defaults" \
  build

idf.py -B build.jetkvm_mini_w \
  -D SDKCONFIG=build.jetkvm_mini_w/sdkconfig \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/jetkvm_mini.defaults;boards/jetkvm_mini_w.defaults" \
  build
```

JetKVM's finished box: an HDMI input on a TC358743, Ethernet (Mini) or an
ESP32-C5 for Wi-Fi (Mini W), a microSD slot, a 240x240 ST7789 screen and two
buttons. Every pin comes from JetKVM's open firmware (github.com/jetkvm/mini);
the details are in the two overlays. The screen comes on from the first boot.

The stock firmware only takes GPG-signed updates, so ESP-KVM goes on over USB:

1. In JetKVM's own web interface, Settings, Advanced, turn on "USB Debugging"
   and restart. Without it the stock firmware disconnects the USB Serial/JTAG
   port about 1.8 s after a power-on.
2. Unplug the target and connect the EXT port (Power EXT) to the computer with
   a data cable. That port is the USB Serial/JTAG and powers the Mini.
3. `espefuse.py summary`. If Secure Boot or flash encryption is burnt, stop:
   the board will not run anything unsigned.
4. Back up the whole flash: "Back up the flash" on the browser flasher, or
   `esptool.py read_flash 0 0x1000000 jetkvm-mini.bin`. It keeps the device's
   own settings. JetKVM also publishes a recovery image per model
   (jetkvm.com/docs/advanced-usage/factory-reset-mini).
5. Flash ESP-KVM over that port (the browser flasher or `idf.py flash`).

On the Mini W the C5 keeps JetKVM's esp-hosted (2.12.3); nothing on it is
reflashed, and this firmware's esp-hosted host talks to it: a user runs the
Mini W over Wi-Fi (discussion #109).
