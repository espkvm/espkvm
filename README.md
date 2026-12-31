<p align="center">
  <img src="docs/icon.svg" width="96" height="96" alt="">
</p>

# ESP-KVM

<p align="center">
  <a href="https://github.com/espkvm/espkvm/actions/workflows/firmware.yml"><img src="https://github.com/espkvm/espkvm/actions/workflows/firmware.yml/badge.svg" alt="Build"></a>
  <a href="https://github.com/espkvm/espkvm/releases/latest"><img src="https://img.shields.io/github/v/release/espkvm/espkvm?sort=semver" alt="Latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/espkvm/espkvm" alt="License: Apache-2.0"></a>
  <img src="https://img.shields.io/badge/ESP--IDF-v6.1-blue" alt="ESP-IDF v6.1">
  <img src="https://img.shields.io/badge/target-ESP32--P4-informational" alt="Target: ESP32-P4">
  <br>
  <a href="https://t.me/espkvm"><img src="https://img.shields.io/badge/Telegram-%40espkvm-26A5E4?logo=telegram&logoColor=white" alt="Telegram: @espkvm"></a>
  <a href="https://x.com/espkvm"><img src="https://img.shields.io/badge/X-%40espkvm-000000?logo=x&logoColor=white" alt="X: @espkvm"></a>
  <a href="https://github.com/orgs/espkvm/discussions"><img src="https://img.shields.io/badge/Discussions-questions%20and%20ideas-8A2BE2?logo=github&logoColor=white" alt="Discussions: questions and ideas"></a>
  <a href="https://github.com/orgs/espkvm/discussions/65"><img src="https://img.shields.io/badge/Feedback-what%20works%2C%20what%20does%20not-2EA44F?logo=github&logoColor=white" alt="Feedback: what works, what does not"></a>
</p>

Like remote desktop, except it does not run on the machine. A small board plugs
into that machine's HDMI output and a USB port, and serves its screen, keyboard
and mouse to a browser. So it still works where remote desktop cannot: a BIOS
screen, a boot menu, a kernel that will not come up, a machine with no operating
system on it at all.

That is an IP-KVM. This one is built from an ESP32-P4 and a Toshiba TC358743
HDMI-to-CSI bridge, and costs a fraction of a commercial KVM-over-IP.

New to the idea? [What an IP-KVM is, and why you might want one](https://espkvm.io/blog/what-an-ip-kvm-is/)
&mdash; what remote desktop cannot do, and where people actually use this.

<p align="center">
  <b><a href="https://espkvm.io/flash/">Flash a board from the browser &rarr;</a></b>
  &nbsp;&middot;&nbsp;
  <a href="https://demo.espkvm.io/">Try the console</a>
  &nbsp;&middot;&nbsp;
  <a href="#quick-start">Quick start</a>
</p>

<!-- The buttons sit below the description on purpose: a search engine quotes the
     first prose in this file, and that should say what the project is rather than
     ask for a star. The ask itself lives in Support, at the bottom. -->
<p align="center">
  <a href="https://github.com/espkvm/espkvm"><img src="docs/star-on-github.svg" height="44" alt="Star us on GitHub"></a>
  &nbsp;
  <a href="https://buymeacoffee.com/dexif"><img src="https://img.buymeacoffee.com/button-api/?text=Buy%20me%20a%20coffee&emoji=&slug=dexif&button_colour=FFDD00&font_colour=000000&font_family=Inter&outline_colour=000000&coffee_colour=ffffff" height="40" alt="Buy me a coffee"></a>
</p>

![The ESP-KVM console driving a real machine: its desktop, a right-click menu open on it, the live status bar, and the video settings panel.](docs/console.webp)

**From whatever you have to hand.** The console is a web page, so the machine
you drive the target from can be a laptop, a phone or a tablet - nothing to
install on either end. Touch gets a trackpad and an on-screen keyboard rather
than a shrunken desktop, the page can be installed from the browser to run
full-screen like an app, and where the link is too thin for video the screen
comes through as text.

<!-- TODO: one image of the console on a laptop, a phone and a tablet side by
     side. It is the fastest way to say "any device" and the table cannot. -->

> **Built on [jrowny/p4kvm](https://github.com/jrowny/p4kvm).** The hard part -
> bringing up the TC358743 and getting frames out of the ESP32-P4's CSI
> receiver - was solved there first, and this project would not exist without
> it. See [Credits](#credits).

## Status

Useful for what it does today, and honest about the rest.

| | |
|---|---|
| Video: follows the target's resolution, MJPEG and H.264 | works; H.264 needs HTTPS |
| Keyboard, mouse, media keys, pasting text in a layout | works; 21 layouts, dead keys included |
| From a phone or a tablet | works; touch trackpad or direct touch with a loupe, pointer stick, pinch zoom and on-screen keyboard |
| Several viewers, one in control | works; plus a view-only sign-in for others |
| VNC: TigerVNC and other clients with Open H.264 or Tight encoding, over TLS | new, off by default |
| Virtual media: boot the target from an image | works; from microSD, the device's flash, a web server or the browser's computer; picked in the console or with the buttons on the device's screen |
| Recording, screenshots, dashcam, timelapse | works; on a microSD card |
| Reading a text screen as text, watching it for words | works; text modes only |
| Macros, runbooks, a scheduler | works |
| The console in another language | new; Belarusian, Chinese (Simplified and Traditional), Lithuanian and Russian, [more welcome](docs/TRANSLATING.md) |
| A command palette (Ctrl+K), your own buttons on the bar | new; the palette also finds every setting by name |
| Notifications to Telegram, ntfy, a webhook or the browser, with a screenshot | works |
| Power, reset and Wake-on-LAN, the power and disk lights | works; power needs an optocoupler or a relay |
| Redfish for server tools such as redfishtool and OpenStack Ironic: power and booting an image at a URL | new, off by default |
| A KVM switch in front of several machines, picked from the console | new; one GPIO to the switch's button, a TESmart switch over the network, any switch with a serial control port, or a typed hotkey |
| HDMI-CEC remote | works; on TC358743 boards |
| A gamepad for a console | works on a Switch |
| Device profiles: pointer, gamepad and video settings for each target | new, the device picks one from HDMI-CEC or the USB guess |
| Screen areas: react when a part of the screen changes, stops changing, matches a saved picture or turns a colour | new |
| The target's serial console, and its log over the network | works |
| ESP-KVM Tools on the target: its name and addresses, the clipboard both ways, a clean shutdown | new; needs [ESP-KVM Tools](https://github.com/espkvm/tools) on the target |
| HTTPS, your own certificate, Let's Encrypt over Tailscale | works |
| Login, two-factor sign-in, reset by a button | works |
| The name the target sees for the USB devices and the monitor: ESP-KVM, plain or your own | new |
| Wi-Fi with up to three known networks, a setup hotspot, Ethernet with Wi-Fi as the backup | works; on boards with a Wi-Fi chip |
| Tailscale, or WireGuard with AmneziaWG and .conf import | works; off by default |
| A network change that cuts the device off goes back by itself; a network watchdog | new |
| Home Assistant over MQTT | works; off by default |
| Updates over the network, with rollback and a trial for remote devices | works |
| A small status display, a battery-backed clock | works; optional |
| A 7-inch touch screen: status, the target's picture as a touchpad, buttons, an on-screen keyboard | new; on the DSI connector |
| The target's screen over USB instead of HDMI, from OS Services running on it | new; built in on the wired JetKVM Mini |
| HDMI audio, in the console and in recordings | new; on TC358743 boards, three wires to the P4 |
| Sound over USB: the device as a USB speaker for the target | new; for boards without HDMI audio, such as the JetKVM Mini |

Every row in detail: [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#what-works-in-detail).

What is coming next is in the [roadmap](ROADMAP.md).

<p align="center">
  <img src="docs/ha.png" width="300" alt="The ESP-KVM device in Home Assistant, its sensors and diagnostics reported live over MQTT.">
</p>
<p align="center"><em>The device in Home Assistant &mdash; every value reported live over MQTT, discovered automatically.</em></p>

**Do not put this on the public internet.** It has a login, two-factor sign-in
and TLS, and has had a security review of my own but not an external one. Secure
boot and flash encryption are off. Each release's checksums are signed: the device
checks them before it installs a release, and you can check a
download before you flash it
([docs/FLASHING.md](docs/FLASHING.md#checking-a-download)). The minisign public
key is `RWT4vgu3y5NjVA5BZXZvWztNO983re08arr7Q+YZKb7G+xeXpm3m1fcg`. Keep it on
a network you trust, or reach it over the Tailscale or WireGuard built into it
([docs/SETUP.md](docs/SETUP.md#reaching-it-from-outside-tailscale-or-wireguard)).

## What 1.0 means

ESP-KVM has settled. From 1.0 on, this stays the same:

- **The API stays.** Everything under `/api/v1` keeps working through 1.x. New fields can appear, but nothing is removed or changes meaning. Setting names count as API too. A change that breaks this waits for 2.0. The details are in [docs/API.md](docs/API.md#stability).
- **Your settings stay.** An update keeps them, and so does a rollback. A settings file exported from the console on one 1.x version imports into a later one.
- **Versions follow semver.** 1.x.0 adds things, 1.x.y fixes them.
- **Updates are signed.** The device checks the project's signature before it installs a release. Your own builds still install from a file or over USB.
- **The board list says who ran what.** It says which boards I run myself, which owners run, and which nobody has reported on yet.

Still keep it off the public internet, see the warning above.

## Hardware

An ESP32-P4 board does the work, a TC358743 capture board turns the target's
HDMI into a stream the P4 can read, and a camera ribbon joins the two. That is
all it takes; an optocoupler for the power button and a small status screen
are optional.

![What the whole thing is: the ESP32-P4 board and the capture board joined by a ribbon, an optional status screen on the pins, and the three things it plugs into - the network, the target machine, and a supply of its own. Drawn to scale.](docs/overview.svg)

**The capture board:** a [Geekworm C790](https://wiki.geekworm.com/C790) or a
[Waveshare HDMI to CSI Adapter](https://www.waveshare.com/wiki/HDMI_to_CSI_Adapter).
The M5Stack Unit PoE-P4 takes its own [Add-on Display In](https://shop.m5stack.com/products/add-on-display-in-for-poe-p4-lt6911d) instead. The JetKVM Mini has one built in. RK628H adapters (Waveshare HDMI to CSI Adapter (B), Radxa, WarpKVM) have a driver that has not run on hardware yet: see [BOARDS.md](docs/BOARDS.md#companion-boards).

**The ESP32-P4 board**, one of these:

| Board | Network | Chip revision | |
|---|---|---|---|
| [Waveshare ESP32-P4-ETH](https://espkvm.io/boards/p4-eth/) | Ethernet | 1.x or 3.x | tested by me on 1.x, by owners on 3.x |
| [Espressif ESP32-P4 Function EV](https://espkvm.io/boards/funcev/) | Ethernet, Wi-Fi | 1.x or 3.x | tested by me on 3.x, 1.x not yet |
| [Waveshare ESP32-P4-NANO](https://espkvm.io/boards/p4-nano/) | Ethernet, Wi-Fi | 1.x or 3.x | tested by owners on 3.x, 1.x not yet |
| [Guition ESP32-P4-M3-Dev](https://espkvm.io/boards/p4-guition/) | Ethernet, Wi-Fi | 1.x or 3.x | tested by owners |
| [Waveshare ESP32-P4-WIFI6-POE-ETH](https://espkvm.io/boards/p4-poe/) | Ethernet with PoE, Wi-Fi | 1.x or 3.x | tested by owners |
| [Waveshare ESP32-P4-WIFI6](https://espkvm.io/boards/p4-wifi6/) | Wi-Fi only | 1.x or 3.x | tested by owners |
| [Waveshare ESP32-P4-WIFI6-DEV-KIT](https://espkvm.io/boards/p4-wifi6-devkit/) | Ethernet with PoE, Wi-Fi | 1.x or 3.x | tested by owners |
| [DFRobot FireBeetle 2 ESP32-P4](https://espkvm.io/boards/firebeetle2-p4/) | Wi-Fi only | 1.x | tested by owners |
| [M5Stack Unit PoE-P4](https://espkvm.io/boards/m5-poe-p4/) | Ethernet with PoE | 1.x | tested by me |
| [Waveshare ESP32-P4-NANO-WIFI6-DB](https://espkvm.io/boards/p4-nano-wifi6-db/) | Ethernet, 5 GHz Wi-Fi | 3.x | tested by owners |
| [Waveshare ESP32-P4-Module-DEV-KIT](https://espkvm.io/boards/p4-module-devkit/) | Ethernet, Wi-Fi | 1.x or 3.x | tested by owners |
| [Espressif ESP32-P4X-C5-Function-EV](https://espkvm.io/boards/funcev-c5/) | Ethernet, 5 GHz Wi-Fi | 3.x | untested |
| [Waveshare ESP32-P4-WIFI6-DB](https://espkvm.io/boards/p4-wifi6-db/) | 5 GHz Wi-Fi only | 3.x | tested by owners |
| [Waveshare ESP32-P4-WIFI6-DB-POE-ETH](https://espkvm.io/boards/p4-poe-db/) | Ethernet with PoE, 5 GHz Wi-Fi | 3.x | untested |
| [VIEWE ESP32-P4-Pi](https://espkvm.io/boards/viewe-p4-pi/) | Ethernet, Wi-Fi | 1.x | untested |
| [M5Stack Unit PoE-P4X](https://espkvm.io/boards/m5-poe-p4x/) | Ethernet with PoE | 3.x | untested |
| [SparkFun IoT RedBoard ESP32-P4 (PoE)](https://espkvm.io/boards/sparkfun-p4-poe/) | Ethernet with PoE | 3.x | untested |
| [SparkFun IoT RedBoard ESP32-P4 (Wi-Fi)](https://espkvm.io/boards/sparkfun-p4-wifi/) | 5 GHz Wi-Fi only | 3.x | untested |
| [Waveshare ESP32-P4-WIFI6-Touch-LCD-7B](https://espkvm.io/boards/waveshare-touch-lcd/) | Wi-Fi only | 1.x or 3.x | untested; a 7" display board |
| [Waveshare ESP32-P4-WIFI6-Touch-LCD-4B](https://espkvm.io/boards/waveshare-touch-lcd-4b/) | Wi-Fi; Ethernet on its pin header | 1.x or 3.x | untested; a 4" display board |
| [Waveshare ESP32-P4-WIFI6-Touch-LCD-XC](https://espkvm.io/boards/waveshare-touch-lcd-xc/) | Wi-Fi only | 3.x | untested; a round 3.4" or 4" display board |
| [Waveshare ESP32-P4-WIFI6-Touch-LCD-7/8/10.1](https://espkvm.io/boards/waveshare-touch-lcd-x/) | Wi-Fi only | 3.x | untested; a 7", 8" or 10.1" display board |
| [JetKVM Mini](https://espkvm.io/boards/jetkvm-mini/) | Ethernet | 3.x | tested by me; a finished box, capture built in |
| [JetKVM Mini W](https://espkvm.io/boards/jetkvm-mini-w/) | 5 GHz Wi-Fi only | 3.x | tested by me; the Mini with Wi-Fi |

"Tested by me" is a board on my desk. "Tested by owners" means people with that board run ESP-KVM on it. "Untested" means nobody has reported back from that board yet. If you have one,
say how it went. Another P4 board? [Every ESP32-P4
board I have looked at](https://espkvm.io/boards/all/) says whether it can work. Rev 3.x silicon runs H.264 three
times faster at 1080p, and it takes its own image: the boot log prints the
revision, and so does the chip, **ESP32-P4NRW32X** with an X being rev 3.x.

To choose between them: the [board catalog](https://espkvm.io/boards/) on the site rates each board out of five, best first, and [compare the boards](https://espkvm.io/boards/compare/) puts them side by side.
Photos, cables, which port goes to the target, cases and status screens are in
[docs/BOARDS.md](docs/BOARDS.md), with what rules a board out if yours is not
listed.

## Quick start

1. **Flash it.** From the browser, in Chrome or Edge:
   [espkvm.io/flash](https://espkvm.io/flash/). Or take your board's
   `espkvm-<version>-<board>-merged.bin` from the
   [releases](https://github.com/espkvm/espkvm/releases) and write it at 0x0:

   ```sh
   esptool --chip esp32p4 -b 921600 write-flash 0x0 espkvm-<version>-<board>-merged.bin
   ```

   Drivers and serial-port notes: [docs/FLASHING.md](docs/FLASHING.md).
2. **Connect it:** the network, HDMI from the target, and the board's USB OTG
   port to the target. Which port that is depends on the board - on the
   P4-ETH it is the MX1.25 header, not the USB-C ([cables](docs/BOARDS.md#cables)).
3. **Open https://espkvm.local/** and sign in as **admin / admin**; it asks for a
   new password first. A board with Wi-Fi and no cable opens a hotspot,
   **ESP-KVM-xxxx**, with the console at `http://192.168.4.1/`.
4. **Trust the device's CA** (Settings &rarr; Security &rarr; Download CA
   certificate, or `http://espkvm.local/cert.pem`) as a trusted authority. The
   picture works without it, but the keyboard, the mouse and H.264 need a page
   the browser trusts.

Certificates of your own, Let's Encrypt over Tailscale, IPv6, the hotspot and
updates: [docs/SETUP.md](docs/SETUP.md).

## If it does not work

The usual causes - the USB lead in the wrong port, an untrusted certificate, a
target that looks for a monitor too early, a reboot to explain - and how to tell
them apart are in [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md). Still
stuck: [Discussions](https://github.com/orgs/espkvm/discussions), with the board,
the capture board and the log from Diagnostics. For a bug, **Diagnostics -> Report a problem** fills in the issue.

## Building from source

The web console lives in a submodule ([espkvm/console](https://github.com/espkvm/console)),
so clone with `--recursive` (or run `git submodule update --init` in an existing
clone). Without git, take `espkvm-<version>-source.tar.gz` from a release (from
0.56.3 on): GitHub's own "Source code" archives leave the submodules out.

```sh
git clone --recursive https://github.com/espkvm/espkvm
tools/install-idf.sh                          # ESP-IDF 6.1, once
. tools/env.sh
cd web && npm ci && npm run build && cd ..    # the console is embedded in the firmware
idf.py build
idf.py -p /dev/ttyACM0 -b 921600 flash
```

There is no `menuconfig` step for the default board: everything it needs is in
`sdkconfig.defaults`. To build for another board, apply its overlay - see
[boards/](boards/README.md).

The console can also be developed against a simulated device, with no hardware
attached at all:

```sh
cd web && npm run dev:mock
```

### Tests

```sh
tools/test.sh          # all of it: the host C and the console, in seconds
tools/test.sh host     # just the C
tools/test.sh web      # just the console
```

## How it works

![The target's HDMI goes to the TC358743 capture board, which feeds the ESP32-P4 over MIPI CSI-2. The ESP32-P4 reaches your browser over HTTPS on the LAN, and plugs back into the target as a USB keyboard and mouse.](docs/diagram.svg)

The P4's hardware JPEG and H.264 encoders compress the picture, and one USB
port presents a keyboard, two pointers and a disk to the target. At 1080p,
MJPEG runs at about 20 fps on any board; H.264 at 25-27 fps on rev 3.x and
8-12 on rev 1.x. From moving the mouse to seeing it: about 60 ms on rev 3.x in H.264, about 180 ms on rev 1.x in MJPEG. The console is one gzipped file of about 70 KB, with nothing
fetched from outside.

Video, input, recording, virtual media, reading the screen, security and
updates, in detail: [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md).

## API

Everything the console does is available over HTTP: settings, video and the
screen as text, recording, virtual media, power, HDMI-CEC, the target's serial
console, and, behind a switch in Settings &rarr; Security, the keyboard and
pointer. The full list, how to sign in, and the WebSocket protocol are in
[docs/API.md](docs/API.md).

To hand it to an AI agent, the device is an MCP server itself, at `/mcp`: make
an agent token in Settings &rarr; Security and add the device to Claude Code
with the command shown there ([docs/API.md](docs/API.md#mcp-on-the-device-mcp)).
There is also a skill, [espkvm/skills](https://github.com/espkvm/skills), for an
agent that can run `curl` and wants the whole API.

### Built by other people

- **[guacamole-espkvm](https://github.com/Crisspii/guacamole-espkvm)** by
  [Crisspii](https://github.com/Crisspii) - an Apache Guacamole protocol plugin,
  so several devices sit in one Guacamole as ordinary connections, with the
  credentials held on the server. It speaks this device's own protocol rather
  than wrapping a browser: H.264 and MJPEG, keyboard, pointer and virtual media.
  Experimental, v0.1.0, tested against Guacamole 1.6.0.

## Repository layout

```
components/
  tc358743/       HDMI bridge driver, EDID profiles
  video_pipeline/ CSI capture, MJPEG and H.264 codecs, published frame store
  kvm_hid/        composite USB HID
  kvm_storage/    microSD and on-flash rescue image, virtual media
  kvm_config/     settings registry and capability registry
  kvm_screentext/ reading a text-mode screen back as characters
  kvm_record/     recording to the card, the dashcam, the timelapse, MP4 remux,
                  screenshots, and the keystroke subtitles
  kvm_runbook/    runbooks: scripted keys and screen waits, run on the device
  kvm_sched/      scheduler: cron lines that fire actions on the device
  kvm_notify/     notifications: Telegram, ntfy, webhook, Web Push
  kvm_web/        HTTP/HTTPS server, REST API, WebSockets, TLS identity
  kvm_webrtc/     H.264 to the browser over WebRTC (ICE-lite, DTLS-SRTP)
  kvm_vnc/        the VNC server: RFB 3.8, VeNCrypt, Open H.264, Tight JPEG
  kvm_net/        Ethernet, WiFi (station/AP + rescue hotspot, captive portal),
                  IPv6, mDNS, Wake-on-LAN, and the VPN clients (WireGuard,
                  or Tailscale through third_party/microlink)
  kvm_atx/        power and reset buttons, power-LED sensing, a KVM switch's button
  kvm_cec/        HDMI-CEC: acting as a TV, remote keys, standby and wake
  kvm_display/    the optional status screen (I2C OLED, round SPI LCD)
  kvm_speaker/    the knock on the board's own speaker (ES8311)
  kvm_timing/     a log of input and frame times for measuring delay
  kvm_log/        the log kept in RTC memory across a restart
  kvm_mqtt/       Home Assistant discovery and state
  kvm_board/      pin map
  esp_tinyusb/    vendored, patched for the mass-storage path
third_party/
  microlink/      submodule: the native Tailscale client
web/              the console (Vue 3 + TypeScript + Vite), a submodule
boards/           per-board build overlays - Function EV, NANO, Guition, PoE,
                  and the rev 3.x twins
tools/            toolchain setup, EDID generation, hardware probes
docs/             what the hardware actually does
```

## In the media

- [Hackaday](https://hackaday.com/2026/07/30/a-capable-kvm-built-with-the-esp32/) - *A Capable KVM Built With The ESP32*
- [CNX Software](https://www.cnx-software.com/2026/07/30/esp-kvm-an-open-source-ip-kvm-solution-based-on-esp32-p4-risc-v-mcu/) - *ESP-KVM - An open-source IP KVM solution based on ESP32-P4 RISC-V MCU*
- [Circuit Rocks](https://blog.circuit.rocks/esp-kvm-turns-an-esp32-p4-into-a-45-open-source-ip-kvm) - *ESP-KVM Turns an ESP32-P4 Into a $45 Open-Source IP KVM*
- [Open Source For You](https://www.opensourceforu.com/2026/07/microcontroller-enables-remote-device-access/) - *Microcontroller Enables Remote Device Access*
- [Solid State Bytes](https://ssbytes.org/p/a-raspberry-pi-that-boots-straight-into-ai-an-esp32-p4-kvm-and-more) - *A Raspberry Pi That Boots Straight Into AI, an ESP32-P4 KVM, and More*
- [LAB1612](https://1612.it/posts/esp-kvm-ip-kvm-esp32-p4/) - *ESP-KVM: un IP-KVM open source con un solo ESP32-P4, alternativa economica a PiKVM e JetKVM* (in Italian; a comparison against PiKVM and JetKVM, fair about what is still missing here - no security review, and one pair of hands)
- [SMZDM](https://post.smzdm.com/p/a70dq2ql/) - *一周两条GBA满帧视频、一块59元新板：ESP32-P4终于"能玩了"，但上手前先看这三个问题* (in Chinese; ESP-KVM is one of three ESP32-P4 projects it weighs up, and it repeats this project's own advice to keep the device on a network you trust)
- [EdigE](http://edige.xyz/news/esp32-p4-hdmi-ip-kvm) - *An ESP32-P4 turned into a real IP-KVM with HDMI, H.264, USB HID and boot images* (in Russian, and it goes into the capture path and the frame budget rather than only the feature list)
- [LearningBot](https://learningbot.tech/newsletter/every-ai-output-in-europe-needs-a-receipt-starting-today/) - *Build of the Week* (a newsletter about the EU AI Act's transparency rules picks ESP-KVM as its build, and likes that one chip has to be a USB peripheral and a capture pipeline at once)
- [RISC-V International](https://www.linkedin.com/pulse/week-risc-v-july-31-2026-risc-v-international-zzxze) - *This Week in RISC-V* (July 31, 2026)
- [私人定制 Blog](https://jinbel.cn/post/1487.html) - *GitHub 开源 ESP-KVM：$45 把 ESP32-P4 变成 IP 远程控制卡* (in Chinese)
- [log8.kr](https://log8.kr/library/esp32-ip-kvm-out-of-band-recovery-2026/) - *ESP32 IP-KVM 홈랩 원격 복구 설계* (in Korean; a recovery-and-security checklist built around the device rather than a review of it)
- [BearBlogtech](https://bearblogtech.ca/espkvm.html) - *ESPKVM an Open Source Kvm with IP and an ESp32* (a build log written after the author's own datacentre KVM died)
- [Wiki4What](https://blog.wiki4what.com/e7u9umv0nmm/) - *ESP-KVM: Give Your AI a Spare Keyboard* (a field guide to letting an AI agent watch a spare computer through the device on an M5Stack Unit PoE-P4, and what to keep it from doing; also [on video](https://www.youtube.com/watch?v=E7U9UMV0NmM))
- [MCU Atlas](https://mcuatlas.com/projects/espkvm/) - *ESPKVM: an open-source IP-KVM on the ESP32-P4* (a project directory entry with a parts list and an editor's read for newcomers)

Also on video in [5 Minutos de Miercoles #22](https://youtu.be/nw-8a1GmJLE?t=342)
(Spanish, with dubbed tracks), and the origin story on
[Habr](https://habr.com/ru/articles/1069442/) (Russian). Waveshare links it from
its [HDMI to CSI adapter wiki](https://www.waveshare.com/wiki/HDMI_to_CSI_Adapter).

## Star history

[![Star History Chart](https://api.star-history.com/chart?repos=espkvm/espkvm&type=date&legend=bottom-right)](https://www.star-history.com/?repos=espkvm%2Fespkvm&type=date&legend=bottom-right)

## Credits

This project exists because of **Jonathan Rowny** and his
**[p4kvm](https://github.com/jrowny/p4kvm)** proof of concept. He was the one
who got an ESP32-P4 to pull frames off a TC358743 at all, and put it out in
the open with a working [demonstration](https://youtu.be/f21f6RnW5Yc) for
anyone to build on. This is that thing built on. Start with his repository and
his video; everything here stands on them.

The history was not carried over into this repository, so the debt is recorded
here instead, and it is a real one. Two pieces of that work represent reverse
engineering that no datasheet would have handed us:

- **the TC358743 bring-up sequence** - PLL dividers, MIPI timing counters, the
  order in which hotplug and the CSI transmitter have to be brought up. One
  wrong register and the result is a black screen with nothing to debug;
- **direct programming of the ESP32-P4's `MIPI_CSI_BRIDGE` registers**, which
  the `esp_cam_ctlr` API does not expose. Espressif's examples target ordinary
  camera sensors, not an HDMI bridge.

Both still carry this firmware. The layers above them - HTTP, WebSockets, HID,
the interface - were rewritten, and the aim is different: p4kvm is explicit
about being a proof of concept, while this tries to be a KVM you would leave
installed. Thank you, Jonathan, for publishing it.

The register sequence also follows the Linux kernel driver
`drivers/media/i2c/tc358743.c` and Toshiba's TC358743XBG functional
specification.

The interface icons follow the Feather and Lucide conventions closely enough
that those sets deserve the credit; see [NOTICE](NOTICE).

The original Xbox gamepad mode, and a check on the capture size at boot, come
from **ZacharyLeahan**'s [fork](https://github.com/ZacharyLeahan/espkvm), which
runs ESP-KVM on an original Xbox. He worked out the XID protocol on a real
console; the descriptor bytes and the vendor requests here are his.

The VNC server is the work of **Jan Heil** ([Gamer08YT](https://github.com/Gamer08YT)),
sent as [pull request #88](https://github.com/espkvm/espkvm/pull/88): the RFB
protocol, VeNCrypt, the one-use sign-in tickets and VNC input kept apart from
the console's.

The Tailscale packet filter, which makes the device follow the tailnet's
access rules, and a check on STUN replies come from JetKVM's
[fork of microlink](https://github.com/jetkvm/microlink) (MIT).

A 3D-printed enclosure for the original parts is published by jrowny on
[MakerWorld](https://makerworld.com/en/models/2961981-esp32-p4-ip-kvm-enclosure).

## Support

ESP-KVM is free and open source. The easiest way to help is to
[star it on GitHub](https://github.com/espkvm/espkvm) - it costs nothing and helps
others find the project. If it saved you a trip to a dead machine and you want to say
thanks, you can [buy me a coffee](https://buymeacoffee.com/dexif) - entirely optional,
and contributions of code, issues and ideas are just as welcome.

Running one? Tell me what works for you and what gets in your way in the
[feedback thread](https://github.com/orgs/espkvm/discussions/65), and how many you
run in the [poll](https://github.com/orgs/espkvm/discussions/60). The firmware
itself sends nothing. If you turn on the update check, your browser also reports
a random id of the device, its board, its version and the chip revision once a
day, so I can count the devices in use (see [SETUP](docs/SETUP.md)).
Questions, ideas and things people built go in
[Discussions](https://github.com/orgs/espkvm/discussions).

To reach me, write in the [Telegram group](https://t.me/espkvm). Release notes and work in progress go out there and on [X](https://x.com/espkvm), and the short clips of features running are on [YouTube](https://youtube.com/@espkvm).

## Licence

Apache-2.0, the same licence p4kvm and ESP-IDF use. See [LICENSE](LICENSE) for
the text and [NOTICE](NOTICE) for the attribution it requires.

One licence for the whole repository, deliberately: the files inherited from
p4kvm have to stay Apache-2.0 whatever the rest does, and a split would mean
every new file needs someone to remember which side it falls on. Apache also
carries an explicit patent grant from contributors, which MIT does not - worth
having on a hardware project, though it says nothing about third-party patents:
H.264 is encumbered no matter what licence sits on this code.
