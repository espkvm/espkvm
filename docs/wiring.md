<!--
SPDX-FileCopyrightText: 2026 Evgenij Spitsyn and ESP-KVM contributors
SPDX-License-Identifier: Apache-2.0
-->

# ATX power control wiring

ESP-KVM can press the target PC's front-panel power and reset buttons and read
its power LED, so the console can turn the machine on, off, hard-off and reset,
and show whether it is running. None of it needs a custom board: two cheap
optocoupler modules and a few jumper wires do the job.

This is optional. With nothing wired, the firmware reports ATX as unavailable
and the console hides the controls. Everything below is set at runtime under
**Settings -> Power** - no rebuild to change a pin or fix a polarity.

![ATX wiring: ESP32-P4 GPIO to PC817 optocouplers to the motherboard front-panel header](atx-wiring.svg)

## Why optocouplers

The target and the KVM must not share a ground through these signals: the front
panel switches sit at the motherboard's own reference, and tying the ESP32
directly to them risks ground loops and, if anything is miswired, the P4. An
optocoupler passes the signal as light, so the two sides stay electrically
isolated. A relay isolates too, and has no polarity to get wrong on the switch
side, but it cannot sense the LED - so an optocoupler is the one kind of part
that covers both directions. If you already own a relay board, see the section
below.

A **PC817 two-channel optocoupler module** (the small board with screw
terminals, about a euro) is all you need - one for the two outputs (power,
reset), one for the LED input. These are "high-level trigger" boards: driving
the input high turns the optocoupler on, which is the firmware default
(`atx_active_high` on). If yours presses on a low instead, flip that setting.

## A relay module instead

A two-channel relay board works for the power and reset buttons, and needs no
firmware change: the pins are driven the same way, and `atx_active_high` covers
a board that triggers on a low. Use one if that is what you have.

What it does not do is the third wire. A relay is a switch, so it cannot sense
the power LED - `atx_led_gpio` stays -1 and the console shows the controls
without a power state. Two other things to expect: the coils want a few tens of
milliamperes each, more than the P4 pin can give, so the board needs its own 5 V
(any relay module worth buying already drives the coil from a transistor), and
the contacts bounce for a millisecond or two on each press. A motherboard
debounces its own front-panel switch and will not care; if yours does something
odd on a press, that is the first suspect.

## The front-panel header

The buttons and LEDs are on the motherboard's front-panel header - the same
block the PC case's power button, reset button and LEDs plug into. Vendors name
and arrange it differently (`F_PANEL`, `PANEL1`, `JFP1`, ...), so there is no
single universal pinout; always read the silkscreen next to the header or the
motherboard manual.

As one example, a common layout groups the signals in two rows like this:

```
        (even pins)                 (odd pins)
   2  PW   power switch        1  PLED+  power LED anode
   4  PW   power switch        3  PLED-  power LED cathode
   6  RES  reset switch        5  HD+    HDD LED anode
   8  RES  reset switch        7  HD-    HDD LED cathode
                               9  NC
```

Yours may differ - confirm the exact pins before wiring.

Two things matter:

- **Power and reset are just switches.** Shorting the two pins is a press;
  there is no polarity to a contact. With an optocoupler output (a transistor),
  though, there *is* a polarity: the collector goes to the pin that reads a small
  positive voltage to ground (measure it with a multimeter on a plugged-in but
  powered-off machine), the emitter to the other.
- **Sense the power LED, not the HDD LED.** `HD` only blinks on disk activity;
  `PLED` tells you the machine is on. LEDs have polarity - wire `PLED+` to the
  module input's `+`, `PLED-` to its `-`.

Many motherboards drive the power LED through a modest series resistor, so a
stock PC817 input module (about 1 kohm in series) may only pass a milliamp or
two and read weakly. If the reported power state is unreliable, lower that
module's input resistor to ~220-330 ohm - the one place a soldering iron might be
needed.

## To the ESP32-P4

Each signal takes one GPIO. The two buttons arrive filled in with pins that are
free on the board the firmware was built for; the LED does not, because it is
the optional wire:

| Signal | Setting | Default GPIO |
|---|---|---|
| Power button output | `atx_pwr_gpio` | 46 |
| Reset button output | `atx_rst_gpio` | 47 |
| Power LED input | `atx_led_gpio` | unassigned - 48 is free for it (3 on the Guition) |
| HDD LED input (optional) | `atx_hdd_gpio` | unassigned |

The LED is left unassigned on purpose. Its input is biased toward "off", so a
pin that nobody wired would report the target as powered down for ever, and no
reading is better than a wrong one. Set it when the third wire is actually
there.

The HDD LED is wired the same way, through another optocoupler channel, from
the case's HDD LED header. With it set, the power button on the rail gets a
second dot that blinks while the target's disk works: a machine that looks
frozen but is busy says so.

Any other free pin does as well - the console's Pins tab draws the header of the
board it is running on, so you can see where the wire actually goes.

You cannot put two things on one pin: a setting naming a GPIO that the board's
own hardware holds, or that another setting is already using, is refused and
says which. The defaults are chosen not to collide with the status display's,
so a device wearing both needs nothing moved.

On the module, the `IN` terminals are the input (driven side) and the `V`
terminals are the output (switched side): for the two button channels the ESP32
drives `IN`, and `V` goes across the button pins; for LED sensing the power LED
drives `IN`, and the ESP32 reads `V`.

## Settings

Under **Settings -> Power**:

| Setting | Meaning | Default |
|---|---|---|
| `atx_enable` | Turn ATX control on | off |
| `atx_pwr_gpio` | Power button GPIO | 46 |
| `atx_rst_gpio` | Reset button GPIO | 47 |
| `atx_led_gpio` | Power LED sense GPIO | -1 (no sensing) |
| `atx_hdd_gpio` | HDD LED sense GPIO, read like the power LED | -1 (no sensing) |
| `atx_short_ms` | Normal press length | 200 ms |
| `atx_long_ms` | Hard-off hold length | 5000 ms |
| `atx_active_high` | Drive high to press (high-level-trigger module) | on |
| `atx_led_ah` | LED reads high when the target is on (both LEDs) | on |

Set the pins and turn `atx_enable` on; the power button at the bottom of the
console's side rail lights up.
If the target reacts to the wrong button, or the reported power state is
inverted, flip the matching polarity setting - no reflash.

## A relay unit instead (M5Stack Unit Relay)

A relay does the buttons the same way: its COM and NO contacts go across the
switch pins, and the signal wire is the button GPIO. Set `atx_pwr_gpio` (or
`atx_rst_gpio`) to that pin and `atx_active_high` on - the relay closes while
the pin is high. One relay is one button, and a relay cannot sense the power
LED. The M5Stack unit takes its signal on the yellow Grove wire. Not tried with
that unit yet.

# A button on the box

A push button on a free GPIO that runs an action - the M5Stack Unit Button on a
Grove port (yellow wire), or any switch to ground. Settings -> Power -> Button
on the box:

| Setting | Meaning | Default |
|---|---|---|
| `btn_gpio` | The button's pin | -1 (none) |
| `btn_press` | What a short press does | nothing |
| `btn_hold` | What a 1.5 s hold does | nothing |
| `btn_runbook` | The runbook, for the "runbook" action | empty |
| `btn_active_high` | The button connects the pin to 3V3, not ground | off |

The actions are the ones a schedule runs: power, a hard off, reset, Wake-on-LAN,
a runbook, save a dashcam clip, a screenshot. On a board with WiFi there are
three more, and each restarts the device into the new mode: "hotspot on/off"
(to its own hotspot, and back to the mode it had), "next network mode" (every
mode the board has, in turn) and "Ethernet / WiFi". A button to ground needs nothing
else: the pin's own pull-up holds it high until it is pressed. Up to four
buttons, each with its own pin and actions (`btn2_*`, `btn3_*`, `btn4_*`).

Two more actions: "power on over USB" sends the wake signal a keyboard key
sends, and "menu on the screen" opens a menu on the status display. In the
menu a short press of any button moves to the next item and a hold picks it.
Reset, a hard off, a restart and a network change ask for a second hold. The
last item is Back, and the menu closes by itself after 20 s without a press.
The screen shows whether the action worked, and why not when it did not.

With virtual media on (Settings, Storage), the menu has a Virtual media item.
It opens a list of the images on the card, the rescue image if there is one,
Eject and Back. A hold offers the image shown to the target, the same as
picking it in the console's Media panel, and the one in the drive has a `*`
in front. Long names show their start on the first line and their end on the
second. While the drive holds an image, the status screen also has a Media
page: the file name, CD-ROM or disk, its size and where it is read from.

Colour screens draw each image as what the target will see: an ISO as a disc
with the file name written round its label, any other image as a USB stick.
A disc spins up when it goes in, and a stick blinks its light. When an image
is mounted from anywhere, the console or the API too, the screen turns to the
Media page.

On the JetKVM Mini both side buttons are buttons here, with their pins fixed:
the top one (SW3) shows the next status page on a press and turns the screen
off or on when held, the bottom one (SW2) opens the menu. The bottom one is
also the password-reset button, which is read only at start-up.

# A KVM switch

A KVM switch between the device and several machines: the machines' HDMI and
USB go into the switch, and the switch's HDMI output and one of its USB ports go
to the device. Use a USB port of the switch's hub, not its keyboard/mouse port:
the virtual drive does not pass through that one. The console's Power menu then
lists the machines by name. Four ways to drive the switch, `kvmsw_mode`:

- `button`: a GPIO wired to the switch's select button. Each press moves it to
  the next machine. For a switch with one button that steps through them all.
- `tesmart`: a TESmart switch with a LAN port, told the machine over the
  network. No wires, so it works on boards with no free pins, such as the
  JetKVM Mini.
- `serial`: a switch with a serial control port (RS-232), told the machine
  over two wires. TESmart's commands, or a text command of your own for any
  other switch.
- `hotkey`: the device types the switch's own hotkey, such as Scroll Lock
  twice and the machine's number. No wires, for a switch with neither.

Settings -> Power -> KVM switch:

| Setting | Meaning | Default |
|---|---|---|
| `kvmsw_mode` | off, button, tesmart, serial or hotkey | off |
| `kvmsw_gpio` | button: the pin wired to the switch's select button | -1 (none) |
| `kvmsw_host` | tesmart: the switch's address, with `:port` if not 5000 | 192.168.1.10 |
| `kvmsw_proto` | serial: TESmart's commands or a text command | TESmart |
| `kvmsw_cmd` | serial, text: the select command | empty |
| `kvmsw_tx` | serial: the pin to the switch's RX | -1 (none) |
| `kvmsw_rx` | serial: the pin from the switch's TX, optional | -1 (none) |
| `kvmsw_baud` | serial: the speed | 9600 |
| `kvmsw_keys` | hotkey: the keys that pick a machine | `scrolllock scrolllock {n}` |
| `kvmsw_direct` | Wired straight to the button, not through an optocoupler | on |
| `kvmsw_ports` | How many machines the switch has, 2 to 16 | 2 |
| `kvmsw_names` | Names for the console, split by commas | empty |
| `kvmsw_ms` | How long each press is held | 200 ms |
| `kvmsw_led_gpio` | Optional: the switch's light for the first machine | -1 (none) |
| `kvmsw_led_ah` | That light reads high while it is lit | on |

## Straight to the button

Most such boards have a small tactile button with one side on ground. Measure
the other side against ground with the switch powered. At 3.3 V or less, wire
that side to the GPIO and join the two grounds (a USB cable between them
already does). With `kvmsw_direct` on, a press pulls the line to ground the way
a finger does, and between presses the pin lets go. It never drives 3.3 V into
the switch.

If the button's side reads 5 V, or you are not sure, use an optocoupler module
like the ATX ones: its output across the button's two pins, `kvmsw_direct` off.

## Which machine is selected

Each press moves the switch to the next machine. The device counts its presses
and starts on the first machine, where such switches start when powered. Press
the switch's own button by hand and the count is off, until the next time the
switch comes back round. The first machine's LED, read the same way as the ATX
power LED, keeps it right: `kvmsw_led_gpio` on that LED's pin.

## TESmart over the network

TESmart's switches with a LAN port take a 6-byte command on TCP port 5000.
ESP-KVM sends the same commands as PiKVM's TESmart driver: `AA BB 03 01 CH EE`
picks machine CH (from 1), and `AA BB 03 10 00 EE` asks which one is picked,
every 10 s and after each change, so a change from the switch's own buttons
shows in the console too. A new switch is at 192.168.1.10. Give it an address on
your network with TESmart's tool, or put the device on its subnet. The switch has
no password: anyone who reaches port 5000 can switch it, so keep it on a network
you trust.

## A serial control port

Many rack switches have an RS-232 port for control. Its signals are +-12 V, so it goes through a MAX3232 module: the
module's TTL side to the device (VCC to 3.3 V, GND, TX to `kvmsw_tx`, RX to
`kvmsw_rx`), its RS-232 side to the switch. Wiring a GPIO straight to an
RS-232 pin damages it. A switch with a 3.3 V TTL header goes straight in.

With `kvmsw_proto` on TESmart the device sends the same 6 bytes as over the
network, at 9600 baud on TESmart's switches. With RX wired it also asks which
machine is picked, so a change from the switch's own buttons shows up. Without
RX the console shows the machine it last asked for.

For any other switch pick "Text command" and copy the select command from its
manual into `kvmsw_cmd`. `{n}` is the machine from 1, `{nn}` the same in two
digits, `{n0}` from 0. `\r` and `\n` are the line ending, `\xHH` is any byte.
For a switch that wants `sw i02` and Enter to pick the second machine, that is
`sw i{nn}\r`. Text commands are send-only: the console shows the machine it
last asked for.

The serial console has a port of its own, so both can be used at once.

## A hotkey

Most cheap switches have no control port but take a hotkey from the keyboard.
Copy it from the manual into `kvmsw_keys`: key names one after another, `{n}`
for the machine from 1, and `+` for keys held together. Scroll Lock twice and
the number is `scrolllock scrolllock {n}`, Ctrl, Alt and the number is
`ctrl+alt+{n}`. Names are the ones runbooks use: letters, digits, `f1` to `f12`,
`enter`, `esc`, `tab`, `space`, `capslock`, `scrolllock`, `pause`, `ctrl`,
`shift`, `alt`, `win` and the arrows.

Many switches read hotkeys only on their keyboard port, so the device's USB goes
there instead of the hub port, and the virtual drive does not pass through. Some
switches also only listen to a plain keyboard, and the device is a keyboard,
mouse and disk in one. Those will not react at all. The console shows the
machine it last asked for.

Buttons on the box, schedules, the menu on the screen and MQTT have a "next
machine" action too, and `POST /api/v1/power/switch` does it from a script.

# Serial console

For a target whose console is a serial port: a NAS with no video output, a
router, a server, a Raspberry Pi, or a PC that redirects its BIOS to COM1.
Three wires - the target's TX to the device's RX, the target's RX to the
device's TX, and ground to ground. TX always goes to RX.

## Which voltage

- **3.3 V logic** (a Raspberry Pi's GPIO 14/15, a router's 4-pin header, most
  single-board computers): straight in.
- **RS-232** (the 9-pin COM port of a PC or a server, often an internal 10-pin
  header too): +-12 V, which destroys a 3.3 V pin. Put a MAX3232 module in
  between - its TTL side to the device, its RS-232 side to the target.
- **5 V TTL**: a level shifter, or at least a divider on the device's RX.

## On the ESP32-P4

Any two free GPIOs; the settings refuse one that is already taken. Avoid GPIO
37 and 38: they are the P4's UART0, and many boards wire a USB-to-serial
bridge to them. On the Function EV board GPIO 5 (J1 pin 16) and GPIO 4 (J1
pin 18) are free, with ground on pin 14.

To try it with nothing attached, bridge the two pins (TX to RX): whatever you
type in the terminal comes straight back.

## Settings

Settings -> Power -> Serial console: turn it on, set the TX and RX pins and
the speed. Linux and most boards run at 115200; a PC BIOS at 115200 or 9600.
The format is always 8N1. It applies at once, no restart.

On a Raspberry Pi, add `enable_uart=1` to `config.txt`: its console then comes
out on GPIO 14 (pin 8, TX) and GPIO 15 (pin 10, RX) at 115200.
