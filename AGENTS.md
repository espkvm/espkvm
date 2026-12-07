# AGENTS.md

Guidance for AI coding agents (and new contributors) working in this repo. Keep
it accurate; update it when the build, layout, or conventions change.

## What this is

ESP-KVM is an IP-KVM firmware for the **ESP32-P4** with a **TC358743** HDMI-to-CSI
capture board: it captures the target's HDMI, presents itself over USB as a
keyboard, mouse and disk (an image read-only, the whole card read-write), and
serves the whole thing to a browser over HTTPS. It is a heavily-rewritten fork of jrowny/p4kvm; only the TC358743
driver and the CSI-bridge programming are inherited. ESP-IDF 6.1.

## Setup, build, flash

```sh
. tools/env.sh                    # ESP-IDF 6.1 env for esp32p4 (installs via tools/install-idf.sh)
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
idf.py menuconfig                 # settings live under the "ESP-KVM" menu
```

- The board is on **/dev/ttyACM0** (USB-Serial-JTAG). It is an ESP32-P4 rev
  **v1.3** (pre-3.0 - matters for H.264, see below).
- `sdkconfig` is gitignored; defaults come from `sdkconfig.defaults` + Kconfig.
- Board pins are Kconfig options (menuconfig -> ESP-KVM -> Board pins / Network /
  Video capture) with Waveshare ESP32-P4-ETH defaults. See `docs/PORTING.md`.

## Web console

The console is Vue 3 + Vite and lives in a **git submodule** at `web/`
([espkvm/console](https://github.com/espkvm/console)). Clone with `--recursive`
(or `git submodule update --init`), or `web/` is empty. It builds to a single
gzipped file that the firmware embeds. **After changing anything under `web/`,
rebuild it and then rebuild the firmware** so the new bundle is embedded:

```sh
cd web
npm run typecheck
npm run build        # writes ../components/kvm_web/assets/index.html.gz
npm run dev          # local dev against a real device
npm run dev:mock     # local dev with a mock backend (no device)
```

Because `web/` is a submodule, a console change is two commits: commit and push
in the `console` repo, then in this repo `git add web` (bump the pinned commit)
and commit. The pin is what the firmware builds against.

## Layout

```
components/
  tc358743/       HDMI bridge driver (inherited; hard-won register sequence)
  video_pipeline/ CSI capture + MJPEG/H.264 encoders behind one frame store
  kvm_hid/        composite USB HID (kbd/abs+rel mouse/consumer) + MSC
  kvm_storage/    microSD mount, bus speed, virtual media (images served read-only)
  kvm_config/     NVS settings, capability registry, thermal guard
  kvm_record/     recording/screenshots to the card, dashcam ring and segments,
                  timelapse, .ts muxer, MP4 remux with chapters, keystroke .srt
  kvm_web/        HTTPS server, REST + WebSocket, auth, self-signed TLS, OTA
  kvm_net/        Ethernet + mDNS + WireGuard (kvm_wg) + native Tailscale (kvm_ts)
  kvm_vnc/        optional authenticated RFB server with Tight/JPEG screen updates
  kvm_board/      pin map (thin: names the Kconfig CONFIG_ values)
  esp_tinyusb/    VENDORED fork of esp_tinyusb (see gotchas)
third_party/microlink/  git submodule (espkvm/microlink, branch idf6): native
                  Tailscale client; bundles the wireguard_lwip stack that BOTH
                  kvm_ts and kvm_wg use (see gotchas)
web/              Vue 3 console (git submodule: espkvm/console)
main/             app_main and start-up order
docs/             HARDWARE-NOTES.md (measured facts), PORTING.md
```

## Conventions

- **Comments say why, not what**, and match the density of the code around them.
  This codebase leans on prose to record hard-won reasoning; keep that.
- **No hard-to-type Unicode in source** (no em dashes, smart quotes, etc.). In
  HTML use entities (`&mdash;`, `&rarr;`). Plain hyphens in C/TS comments.
- New files carry the Apache-2.0 SPDX header used across the tree.
- **Don't rip out unfinished features - mark them disabled with a reason.** The
  capability registry (`kvm_config`) reports every feature as compiled (Kconfig)
  + available (probe) + enabled (setting); the UI shows a disabled control with
  the device's own reason rather than a control that fails. `net_static` and the
  disabled SD upload/delete are the examples to follow.
- **A changed or new console string lands in every shipped language.** Text
  in `t()` is keyed by its English, so editing a sentence orphans its
  translations. In the same change, run `node tools/i18n_strings.mjs` and
  fill what `--missing <code>` lists in `web/locales/<code>.json`. When only
  the English changed, add the new key and keep the old one: older releases
  read the same file. `--prune` clears keys no recent release uses. CI warns
  when a language is behind or old keys pile up.
- **A REST change lands in two repos.** The agent-facing skill that documents
  this API lives in [espkvm/skills](https://github.com/espkvm/skills)
  (`plugins/espkvm/skills/operate/SKILL.md`), and the MCP server in
  [espkvm/mcp](https://github.com/espkvm/mcp). Change an endpoint's shape, its
  auth, or one of its error codes and update them too - a document that drifts
  from the API is worse than none.
- Keep commits small and messages short and imperative, matching the log.
- Versions come from git tags (`v.0.X.Y`); a tag triggers the CI release. Record
  user-facing changes in `CHANGELOG.md` under `[Unreleased]`.

## Hard-won gotchas (don't relearn these)

- **esp_tinyusb is vendored** at `components/esp_tinyusb`, not pulled from the
  registry. It is a fork with its storage-backed MSC removed so ESP-KVM can
  supply its own `tud_msc_*_cb` serving a file; `CFG_TUD_MSC` is forced on in
  its `tusb_config.h`. Do not re-add the managed `espressif/esp_tinyusb`
  dependency, and do not expect its MSC storage APIs to exist.
- **One WireGuard stack for both VPNs.** esp_wireguard is gone; both the classic
  WireGuard client (`kvm_net/kvm_wg.c`) and native Tailscale (`kvm_net/kvm_ts.c`)
  run on the `wireguard_lwip` stack bundled in the microlink submodule - two
  separate WireGuard-lwIP stacks would clash on ~61 shared symbols and fail to
  link. kvm_wg uses its classic mode (own UDP socket, direct output to the peer);
  kvm_ts uses microlink's magicsock mode (DERP/DISCO). Consequences to keep in
  mind: (1) `wireguardif_disable_socket_bind()` is a GLOBAL toggle microlink flips
  for magicsock, so only ONE backend may be active at a time - the settings store
  enforces it (a write that enables one clears the other, under the save's lock;
  `kvm_vpn_wake.h` wakes the one that is off first), and switching TS->WG at
  runtime may need a reboot; (2) the raw lwIP `netif_add` still aliases esp_netif's handle in
  `netif->state`, so `CONFIG_ESP_NETIF_BRIDGE_EN=y` stays (flips
  `LWIP_ESP_NETIF_DATA` on); (3) microlink calls raw lwIP from its own tasks, so
  `CONFIG_LWIP_TCPIP_CORE_LOCKING=y` is required and those calls take the core
  lock (`ml_lwip_lock.h`; kvm_wg wraps its calls in `LOCK_TCPIP_CORE`). Both
  tunnels are brought up on their own worker tasks, never under a mutex held
  across the blocking connect.
- **microlink is a submodule fork on branch `idf6`** (`third_party/microlink`,
  discovered via `EXTRA_COMPONENT_DIRS` in the top CMakeLists). Edits to microlink
  go THERE, not `~/projects/microlink`. It was ported to IDF 6 / mbedTLS 4 (RNG is
  PSA; chachapoly and ssl_conf_rng are gone; `nonstring` for GCC 15) and needs
  `CONFIG_MBEDTLS_{CHACHA20,POLY1305,CHACHAPOLY}_C=y` (no WiFi supplicant on the P4
  to pull them in). A P4 rev <3.0 needs `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y` +
  `REV_MIN_100` + `CPU 360 MHz` or it will not boot.
- **mbedTLS 4 / PSA crypto.** IDF 6 dropped the legacy pk / ctr_drbg API. Keys
  come from `psa_generate_key` + `mbedtls_pk_copy_from_psa`; the X.509 writer
  takes no RNG callback. PBKDF2 and HMAC are hand-rolled over PSA (not public in
  mbedTLS 4).
- **microSD needs the slot's IO LDO.** On the P4-ETH and the Function EV the
  slot's pins are powered by LDO_VO4 (`CONFIG_KVM_SD_IO_LDO_CHAN`). With it on
  the bus runs at 40 MHz and writes work, even on rev 1.3; without it reads fail
  above 4 MHz and rev 1.3 cannot write. The clock is found per card: a ladder
  40/20/10/4/2 MHz at mount, a step down on any failed transfer, probes back up
  when idle. `kvm_storage_writable()` is true on rev 3.x or with the LDO set.
  Mount uses a retry loop; it never blocks start-up.
- **H.264 needs HTTPS in the browser** (WebCodecs is a secure-context API) and,
  on this chip revision, an ISP colour-convert detour the encoder forces
  (rev < 3.0). It is a bandwidth win, not a frame-rate win.
- **OTA can roll back.** A network-flashed image occasionally comes up without
  the web server and the next reset reverts to the previous slot; USB-flashing
  the same image is reliable. Watch for it with a serial monitor attached.
- Don't ever reformat a card that won't mount - it may be the operator's.

## Verifying a change

- `idf.py build` clean, no new warnings; boot log has no `E (` from init.
- Test on real hardware where it matters (video, HID, TLS, virtual media). The
  device is attached to this machine; `curl -k https://espkvm.local/` reaches it.
- For the console, `npm run typecheck` and a look in a browser.
