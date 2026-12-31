# API

Everything the console does is available over HTTP and two WebSockets. This
page lists all of it. The console itself is the reference client: what it
sends is in `web/src`.

## Stability

From 1.0 on, `/api/v1` keeps working through every 1.x release. An endpoint is not removed, and a field keeps its name and meaning. New endpoints and new fields can appear, so a client should skip what it does not know. The setting keys in `/api/v1/settings` count as API too. A change that would break this waits for 2.0.

The tools for chasing a problem are left out of this, so they can follow what the problem needs: `/system/memory`, `/system/coredump`, `/system/usbprobe`, `/system/pinprobe` and `/video/timing`. WebSocket messages not listed below are left out too.

## Signing in

The device keeps a session in a cookie, `kvm_session`, good for 12 hours. Sign
in once and send the cookie back:

```sh
curl -sk -c jar -H 'Content-Type: application/json' \
  -d '{"user":"admin","password":"..."}' https://espkvm.local/api/v1/auth/login
curl -sk -b jar https://espkvm.local/api/v1/system/info
```

With two-factor sign-in on, a login without `code` (or with a wrong one)
answers 401 with `"needCode": true`; send it again with `"code"`.

A request without a valid session gets 401. While the default password is
still in force, a session reaches only the `/api/v1/auth/` endpoints.

## Three rules for writes

- **POST, PUT and DELETE must say they are meant.** Send either a JSON body
  (`Content-Type: application/json`) or the header `X-ESP-KVM: 1`. An upload,
  which is not JSON, needs the header. Anything else is refused: a form on
  another site can send neither.
- **A browser's `Origin` must match the device.** curl and scripts send none,
  which is fine.
- **The keyboard, pointer and gamepad endpoints, `serial/send` and the
  snapshot need the agent API.** It is off by default: Settings &rarr; Security &rarr; Agent
  REST API. Without it these answer 403. Reading the screen, runbooks,
  virtual media and power do not need it.

## A viewing token

`POST /api/v1/auth/token` makes a token for a dashboard or a camera
integration, and says what it is once; the device keeps only its hash.
`DELETE` the same throws it away. The token opens only the picture: `/stream`,
`/api/v1/video/frame.jpg` and `/api/v1/video/status`. Send it as
`Authorization: Bearer <token>`, or as `?token=` for a client that can only
be given a URL.

## Endpoints

### Device and settings

| | |
|---|---|
| `GET /api/v1/capabilities` | what this device can do, and why it cannot do the rest. `/api/capabilities` answers the same |
| `GET /api/v1/settings`, `PUT` | settings, validated and applied as a whole |
| `GET /api/v1/settings/schema` | title, range and help text for every setting; `profile: true` on the ones a device profile can hold; `labels` (what the console shows for each choice), `unit`, and `showIf: {key, eq}` or `{key, ne}` for a setting shown only while another one holds a value |
| `GET /api/v1/regions` | screen areas: each one's rectangle (parts of the frame, 0..1), mode (`change`, `still`, `like`, `unlike`, `colour`), threshold (% of the area that must differ), hold (seconds), colour, `notify`, `clip`, and `live`: whether it is on, how far off it is, its main colour, how many times it fired |
| `POST /api/v1/regions`, `/remember` | replace all the areas (`{"regions": [...]}`, up to 8, names unique), or save what area `{"id"}` shows now for `like` / `unlike` |
| `GET /api/v1/profiles` | device profiles: the list, the active one, whether it was picked by hand, the presets, and what is attached now (`seen`: CEC name and vendor, USB OS). `welcome: true` on a device whose first password was just set (the console asks what it will see), `tourSeen`: the firmware version the console's overview of features was last closed on (`""`: never), `suggest`: a preset id for the attached device when it names itself over CEC and no profile fits it |
| `POST /api/v1/profiles`, `/update`, `/delete`, `/select` | make one (`{"name", "from": "current"\|"empty"\|<preset>, "match", "set", "select"}`), change one (`{"id", "name", "match", "set", "unset"}`), delete one, or pick one by hand (`{"id"}`). Default (id 0) cannot be deleted. Each answers with the list, plus `"reboot": true` when the gamepad or the EDID moved and a restart applies it. Settings read and written through `/api/v1/settings` are the active profile's |
| `POST /api/v1/profiles/dismiss` | `{"welcome": true}` ends the first-run question, `{"tour": "<version>"}` closes the overview on that version, `{"preset": "<id>"}` stops `suggest` offering that preset. Answers with the list |
| `GET /api/v1/locale` | the console language kept on the device, as its JSON file (see [TRANSLATING.md](TRANSLATING.md)), or 404 for English. Needs no sign-in, so the sign-in page opens in it too |
| `PUT /api/v1/locale`, `DELETE /api/v1/locale` | keep a language file on the device (the body, at most 512 KB, in the flash `storage` partition) or go back to English. The device stores the file as it is: the console checks it each time it loads it |
| `POST /api/v1/settings/reset` | put every setting back to its default |
| `GET /api/v1/system/info` | version, uptime, free memory, chip temperature and revision (`chipRev`, 301 = v3.1), how the running version was installed (`installVia`: `url`, `upload`, `slot`, `rollback`, `usb`, `flash`, or empty when an older build left no record), thermal state, network, ATX power state, the VPN (`wg.up`, `wg.awg` while AmneziaWG is in use, `wg.error` saying why WireGuard did not start) |
| `GET /api/v1/system/memory` | each heap (internal, DMA, PSRAM) with its largest free piece and the lowest it has been, and every task's stack: where it is, its size and how close it has come to the end |
| `GET /api/v1/system/log` | the device's own log, as a file |
| `GET /api/v1/system/coredump`, `DELETE` | the crash dump a panic left in flash, as a file, or throw it away |
| `POST /api/v1/system/update` | firmware image, written to the spare slot. `?trial=600` puts it on trial (60 to 3600 s): it goes back to the old image unless kept in time. `?signed=1` holds the image to the release signature sent just before, and refuses it if it does not match |
| `POST /api/v1/system/update/signature` | `{"version", "sums", "minisig"}`: a release's `sha256sums.txt` and `sha256sums.txt.minisig` as published. The device checks them with the key built into it and keeps this board's checksum for the next upload with `?signed=1`, for 10 minutes. 422 with the reason when the signature is not good |
| `POST /api/v1/system/install`, `GET` | `{"version"}`: the device fetches that published release and installs it. GET is the progress. `"trial": 600` as above. A release from 0.88.0 on must carry a good signature from the project's key (see [FLASHING](FLASHING.md#checking-a-download)), or nothing is written |
| `POST /api/v1/system/update/keep` | keep the update that is on trial. `trialSeconds` in `/system/info` says how long is left, 0 when none is |
| `POST /api/v1/system/update/rollback` | drop the update that is on trial and restart onto the old image |
| `POST /api/v1/system/boot-slot` | boot the other slot on the next restart |
| `POST /api/v1/system/restart` | restart, for settings that need one |
| `GET /api/v1/usb` | the target's USB port: `inMax` IN endpoints and `memMax` bytes of USB memory, the `functions` in bit order with their IN and OUT endpoints (`eps`), the IN endpoints and bytes of every set of them (`sets`, indexed by the bit mask), the set on the cable since boot (`on`) and the ones left out for lack of room (`leftOut`) |
| `GET /api/v1/system/usbprobe` | the target's USB enumeration fingerprint and the OS guessed from it |
| `GET /api/v1/system/pinprobe?pins=19,20` | how fast each pin is switching, and the level it sat at. Only listens; `&test=<pin>` drives a 48 kHz square wave on a free pin to prove it counts |
| `GET /api/v1/pins` | the board's expansion header, and which GPIOs it leaves free |
| `POST`/`GET /api/v1/wifi/scan` | start a scan, then read what it found (boards with an ESP32-C6): `status`, `aps` (`ssid`, `rssi`, `auth`, 0 = open), and `error` when it failed |
| `POST /api/v1/wifi/coproc/update` | install the Wi-Fi chip firmware this build carries. Progress is under `coproc` in `/api/v1/system/info`, and the device restarts when it is done. 404 when the build carries none, 409 when the chip is not running (not in a Wi-Fi mode) or busy |
| `GET /api/v1/tailscale` | `state` (`off`, `waiting`, `connecting`, `login`, `refused`, `up`), `address`, `name`, `loginUrl`, `error`, `keyExpiry`, `keyExpired`, `relay` (`region`, `up`), and `peers`: `ip`, `name`, `user`, `userName`, `online`, `path` (`direct` or `relay`), `endpoint`, `relay`, `ms`, `msDirect` |
| `POST /api/v1/tailscale/logout` | leave the tailnet and forget its keys. 409 when the request itself came over Tailscale, 503 when Tailscale is not running |

### Sign-in and certificates

| | |
|---|---|
| `GET /api/v1/auth/session` | whether a login is required, who is signed in (`user`, empty before sign-in), whether two-factor is on and a viewing token exists, `viewOnly` (signed in as the viewer) and `viewer` (a viewer password is set) |
| `POST /api/v1/auth/login`, `/logout`, `/password` | the session, and changing the sign-in. `/password` takes `current` and `next`, and an optional `user`, the new username. With `user` the password can stay as it is: leave `next` out. The username changes only here, a `PUT /api/v1/settings` that changes `sec_user` gets 400, one that repeats it is fine. Every session ends on a change. On the setup hotspot the first password also takes `network` (`ethernet`, `wifi` with `ssid` and `wifiPass`, or `ap` with `apPass`) - the choices are in the session's `setupNetwork` - and the device restarts |
| `POST /api/v1/auth/viewer` | the view-only sign-in: `current` (your password) and `next` (the viewer's password, or empty to turn it off). The viewer signs in as user `viewer`, with no two-factor code. Every view-only session ends on a change |
| `POST /api/v1/auth/2fa/begin`, `/enable`, `/disable`, `/recovery` | set up two-factor sign-in (a secret and its QR code), confirm it with a code, turn it off, or make new recovery codes; the last three take `password` and `code` |
| `POST /api/v1/auth/token`, `DELETE` | the viewing token, above |
| `GET /api/v1/tls`, `PUT`/`DELETE /api/v1/tls/cert` | install your own certificate and key, or go back to the device's own |
| `POST /api/v1/tls/acme` | get or renew the Let's Encrypt certificate now; `{"staging":true}` uses the test CA. Progress is in `acme` of `GET /api/v1/tls` |
| `GET /cert.pem` | the device's CA certificate, to import and trust the device (also on port 80) |

### Video and the screen

| | |
|---|---|
| `GET /api/v1/video/status` | resolution, frame rate, bitrate, encoder load, viewers, whether this mode can be read as text, `frames` / `frameAgeMs` (frames captured since boot and how long ago the last one came), `lagMs` (how long a frame waits and how long sending takes), `profile` (the active device profile's id), `hdd` (the target's HDD LED is lit or blinking; null when it is not wired), `kvmSwitch` (the KVM switch: `machine`, null while it is not known yet, `machines`, `busy`, and `error` when a TESmart, serial or hotkey switch did not take the last command; null when there is none), and `csi` (the CSI link as last sampled: `clkHs`, `stop` for the data lanes, `stopClk`, `phyErr`, `ageMs`; see [TROUBLESHOOTING](TROUBLESHOOTING.md#the-hdmi-signal-is-there-but-no-picture)) |
| `GET /api/v1/viewers` | the open consoles, one per control socket: `ip`, `control` (holds control), `viewOnly` (signed in as the viewer), `you` (the asker's own sign-in). A VNC client also has `kind: "vnc"`, `encrypted` and `seconds` (connected for) |
| `POST /api/v1/video/reconnect` | offer the HDMI source a fresh start: a hotplug cycle, or a reset of the capture chip where there is no hotplug line. The target sees a monitor replugged |
| `GET /api/v1/video/frame.jpg` | one HDMI frame as a JPEG, on either codec. Returns 503 during USB screen sharing |
| `GET /api/v1/video/timing?do=start\|read\|stop` | a log for measuring input-to-picture delay without the network in it, on the device's clock: `inputs` (`[us, fn, id, firstByte]` when a HID report left on USB) and `frames` (`[seq, landedUs, encodedUs, sentUs]`, where `seq` is the one in the `/video` header). It holds memory only between start and stop |
| `GET /api/v1/screen/text` | the screen as characters when the target is in a text mode; 204 when it is showing a picture |
| `GET /stream` | MJPEG as `multipart/x-mixed-replace`; answers 409 while H.264 is selected or USB screen sharing supplies the picture |
| `POST /api/v1/video/webrtc` | WebRTC signaling: `{"sdp": offer}` in, `{"id", "sdp": answer}` out, no trickle. The offer must have one video m-line with H.264 packetization-mode 1 and a SHA-256 fingerprint. 409 while MJPEG runs or WebRTC is off, 503 when it is not ready. The session ends with the sign-in |
| `DELETE /api/v1/video/webrtc?id=N` | close WebRTC session N; 204 |
| `POST /api/v1/video/webrtc/sound?id=N&on=1` | the target's sound in WebRTC session N on (`on=0`: off). The offer has to carry an Opus audio m-line too; nothing is sent until this is on |

### VNC

A VNC server for clients such as TigerVNC and Remmina, off by default: Settings, Video, VNC server. It needs a password of 1 to 8 printable ASCII characters first, a limit of VNC's own sign-in. The picture goes out as H.264 to a client that knows Open H.264 (encoding 50, TigerVNC 1.13 and later with H.264 built in), when the device streams H.264. HDMI video also supports Tight/JPEG. USB screen sharing only supplies H.264, so a VNC client needs encoding 50 to see that picture. RealVNC Viewer and the macOS screen sharing app support neither.

The server offers VeNCrypt (TLS with the device's certificate, then the VNC password) and plain VNC authentication. Plain VNC sends the picture and the keys unencrypted, so use it on your own network or over Tailscale. It does not take clients that come over the device's hotspot unless `vnc_hotspot` is on.

One client at a time. A new client that signs in takes over from the one before it. The H.264 stream is the one the browser gets. The JPEG quality follows the client's quality setting. While a client is connected it is listed in `GET /api/v1/viewers` with `kind: "vnc"`.

Settings: `vnc_enable`, `vnc_port` (5900), `vnc_hotspot`, and `vnc_pass`, which is written but never read back.

| | |
|---|---|
| `POST /api/v1/vnc/session` | a one-use password for the VNC client, good for 60 s: `{"ticket", "port", "expiresIn", "uses"}`. The configured password keeps working. Changing a VNC setting cancels unused tickets |

### Sound

| | |
|---|---|
| `GET /api/v1/audio` | the HDMI audio receiver: on or not, the sample rate, the level, readers, overruns |
| `GET /api/v1/audio/clip.wav?s=N` | the next N seconds (1..10) as a WAV file |

### Recording

| | |
|---|---|
| `POST /api/v1/record/start`, `/stop`, `GET /api/v1/record/status` | record the screen to VIDEO/ on the card; `?seconds=` for a set length, `?every=` for a timelapse. `audio` in the status says whether the recording has sound |
| `POST /api/v1/record/event` | save a dashcam clip now: the past in memory plus `dashcam_post_s` after |
| `POST /api/v1/screenshot` | save a screenshot to SCREENSHOTS/ on the card |
| `GET /api/v1/captures`, `GET /api/v1/captures/file?path=`, `POST /api/v1/captures/delete?path=` | list, download and delete recordings and screenshots |
| `POST /api/v1/captures/upload?path=`, `GET /api/v1/captures/upload`, `POST /api/v1/captures/upload/cancel`, `POST /api/v1/captures/upload/test` | send a recording or a screenshot to the WebDAV folder in the settings (a recording takes its .srt along), see the queue and how each file went, stop it, or check the folder. With `up_dav_ev` set, finished files are queued by the device itself (`"auto":true`). A queued item with `retryIn` > 0 waits for the server, which did not answer |
| `GET /api/v1/captures/search?q=` | find a phrase in the screen text saved with recordings; each answer says which file and how far in |

### Keyboard, pointer and gamepad

These need the agent API, and answer 409 when no target is attached.

| | |
|---|---|
| `POST /api/v1/hid/key` | `{"modifier","keys":[usage,...],"hold_ms"}`: press a chord, then let go. HID usage codes, not names |
| `POST /api/v1/hid/type` | `{"text"}`: type US-ASCII, up to 80 characters a request; send longer text in several |
| `POST /api/v1/hid/move`, `/click` | `{"x","y"}` in 0..32767 across the screen; `/click` takes `"button"` too and clicks there |
| `POST /api/v1/hid/pad` | `{"press":["a"],"hat":"up","ms":100}` taps buttons and holds them up to 2 s; `{"buttons","hat","lx","ly","rx","ry"}` sets the whole state and leaves it held, `{"buttons":0}` lets go. Names are the Switch's; Xbox words (`lb`, `rt`, `start`...) work too |
| `POST /api/v1/hid/reattach` | present the keyboard and mouse to the target again, as if the cable had been pulled and put back. Does not need the agent API |

### Virtual media

| | |
|---|---|
| `GET /api/v1/storage/images` | disk images on the card and in flash, and which one is active. `url` is the image at a URL: `url` (without a password or query: `msc_url` itself is a secret setting), `state` (`off`, `connecting`, `ready`, `error`, retried while it fails), `message`, `size`. `browser` is a file a console tab serves: `state` (`off`, `serving`, `waiting` for the tab to come back), `name`, `size` |
| `POST /api/v1/storage/upload`, `/rescue`, `/delete` | manage the images; a file of 4 GB and over goes in parts, each with `&offset=` |
| `PUT /api/v1/settings` `{"msc_url":"https://.../x.iso","msc_image":"@url"}` | boot from a URL without copying the image: the device reads it with HTTP Range requests as the target asks. `@rescue` and `@wholesd` are the other reserved names |
| `WS /ws/media` | a console tab serves a file of its own computer as the drive (`"@browser"`). Binary messages, described at the top of `components/kvm_web/media_ws.c`; operator sign-ins only |
| `POST /api/v1/storage/fetch`, `GET` the same, `POST .../fetch/cancel` | the device downloads `{"url","dest":"card"\|"rescue","name"}` itself; GET is the progress |

### Power, HDMI-CEC and the target's logs

| | |
|---|---|
| `POST /api/v1/power/click`, `/hold`, `/reset` | ATX: tap power, hold power for a hard off, tap reset |
| `POST /api/v1/power/switch?machine=N` | KVM switch: go to machine N (from 1), or to the next one without `machine`. 409 when no switch is set up. Where it is: `kvmSwitch` in `/api/v1/video/status` |
| `POST /api/v1/power/wake` | send a Wake-on-LAN magic packet to the target's MAC |
| `POST /api/v1/power/usb` | send the USB wake signal, as a keyboard key does: wakes a sleeping target, and one that is off if its BIOS powers on from USB. Waits up to 3 s and answers `{"status":"awake"\|"woke"\|"no answer"}` |
| `GET /api/v1/cec` | HDMI-CEC: the devices on the line (name, vendor, power state) and the last messages |
| `POST /api/v1/cec/key`, `/power`, `/send`, `/scan` | send a remote key (`{"key":"up"}`), `{"action":"standby"\|"wake"}`, a raw message (`{"hex":"04 8f"}`), or look for devices again; `"la"` picks a device other than the active one |
| `GET /api/v1/serial` | the target's serial console: on or off, pins, speed, byte counts |
| `GET /api/v1/serial/log` | the last `?bytes=` (default 4096) from it, as text |
| `POST /api/v1/serial/send` | `{"text":"root","enter":true}`; needs the agent API |
| `GET /api/v1/netlog` | the target's log over the network (netconsole or syslog): listening or not, port, packets, last sender |
| `GET /api/v1/netlog/log` | `?since=N` for what came after position N (the reply's `X-Log-Pos` is where to ask from next); without it, all 64 KB kept, as a file |
| `GET /api/v1/tools` | ESP-KVM Tools on the target: `mode`, `port`, `connected`, and once it is connected `version`, `os` and `ops` (what it can do) |
| `GET /api/v1/tools/info` | the target machine, as the program reports it: name, OS, uptime, addresses |
| `GET`/`POST /api/v1/tools/clipboard` | the target's clipboard as `{"text"}`, up to 64 KB |
| `POST /api/v1/tools/power` | `{"action":"shutdown"\|"reboot"}`, done by the program on the target. Its errors become 403 (not allowed there), 409 (no desktop, or locked), 400 and 502. It is 409 also when it is not connected, and 504 when it does not answer |

### Automation and notifications

| | |
|---|---|
| `POST /api/v1/runbooks/run`, `/stop`, `GET /api/v1/runbooks/status` | run a saved runbook by name, stop it, see which step it is on |
| `POST /api/v1/schedules/run`, `GET /api/v1/schedules/status` | fire a saved schedule now, or see the device clock and what last fired |
| `POST /api/v1/notify/test`, `GET /api/v1/notify/status` | send a test notification (to every channel set up, or with `{"channel":"notify_ntfy_ev"}` to that one channel, 400 for a channel there is not), or see whether the last one got through; `ready` says which channels are set up, keyed by their routing setting |
| `GET /api/v1/push`, `POST /api/v1/push/subscribe`, `POST /api/v1/push/remove` | Web Push: the device's key and the browsers it notifies (see NOTIFICATIONS.md) |
| `POST /api/v1/notify/chats` | look up the Telegram chats the bot can write to; the list comes in `GET /api/v1/notify/status` |

What a webhook receives is in [NOTIFICATIONS.md](NOTIFICATIONS.md).

## Redfish

A small part of [Redfish](https://www.dmtf.org/standards/redfish), the server-management API of iDRAC, iLO and other BMCs, so tools that speak it can drive the target. Checked with redfishtool and with sushy, the client of OpenStack Ironic and Metal3. Off by default: Settings, Security, Redfish. It needs its own password (`redfish_pass`, written but never read back). Tools sign in with HTTP basic auth, any user name and that password. Failed attempts count toward the console's lockout. The Redfish password opens power and virtual media only.

| | |
|---|---|
| `GET /redfish/v1` | the service root, open without a password |
| `GET /redfish/v1/Systems`, `/Managers`, `/Managers/1/VirtualMedia` | the collections, one member each, so a client can walk from the root |
| `GET /redfish/v1/Systems/1` | the target. `PowerState` comes from the power LED when one is wired, otherwise `On` while HDMI has a picture and `null` without one |
| `POST /redfish/v1/Systems/1/Actions/ComputerSystem.Reset` | `{"ResetType": ...}`. With ATX wiring: `On`, `ForceOff` (holds the button), `GracefulShutdown` and `PushPowerButton` (press it), `ForceRestart` (the reset button). Without it only `On`, which sends Wake-on-LAN and the USB wake signal |
| `GET /redfish/v1/Managers/1` | the device itself, with its firmware version |
| `GET /redfish/v1/Managers/1/VirtualMedia/Cd` | the virtual drive. For an image at a URL, `Image` shows it without its query and password |
| `POST .../VirtualMedia/Cd/Actions/VirtualMedia.InsertMedia` | `{"Image": "https://..."}`: the console's image at a URL, booted straight from the web server. Virtual media must be on (Settings, Storage) |
| `POST .../VirtualMedia/Cd/Actions/VirtualMedia.EjectMedia` | empties the drive |
| `PATCH /redfish/v1/Managers/1/VirtualMedia/Cd` | `{"Image": url}` inserts, `{"Image": null}` or `{"Inserted": false}` ejects, for clients that patch rather than call the actions |

POST and PATCH need `Content-Type: application/json`. A web server that wants a password takes it in the URL, `https://user:pass@host/image.iso`. Answers to actions are `204 No Content`, errors are Redfish error objects.

```
curl -k -u admin:REDFISH_PASSWORD -H 'Content-Type: application/json' \
  -d '{"Image":"https://example.com/debian.iso"}' \
  https://espkvm.local/redfish/v1/Managers/1/VirtualMedia/Cd/Actions/VirtualMedia.InsertMedia
curl -k -u admin:REDFISH_PASSWORD -H 'Content-Type: application/json' \
  -d '{"ResetType":"ForceRestart"}' \
  https://espkvm.local/redfish/v1/Systems/1/Actions/ComputerSystem.Reset
```

## WebSockets

Four sockets, all behind the session cookie. All numbers are little-endian.
The codes are in [`components/kvm_proto/include/kvm_proto.h`](../components/kvm_proto/include/kvm_proto.h),
a header-only component a client written in C can use as it is.

### `/ws`: input and control

Binary; the first byte is the message.

| Client to device | |
|---|---|
| `0x01` mouse, absolute | buttons u8, x u16, y u16 (0..32767), wheel i8, pan i8 |
| `0x02` mouse, relative | buttons u8, dx i16, dy i16, wheel i8, pan i8 |
| `0x03` keyboard | modifier u8, keys u8[6] (HID usages) |
| `0x04` consumer key | usage u16 (0 lets go) |
| `0x05` release all | |
| `0x06` ping | also asks for the status |
| `0x07` take control | become the controlling client; whoever held it loses it |
| `0x08` gamepad | buttons u16, hat u8 (8 = none), lx, ly, rx, ry u8 (128 = centre) |
| `0x0a` USB screen | revision u32 asks for the state when it has changed. Add enabled u8 and display u8 to set it: display 0 picks any screen, N the Nth in the list, 255 only turns it on or off. Ignored on boards without USB screen sharing |

| Device to client | |
|---|---|
| `0x81` status | flags u8 (bit 0: the target has the USB devices, bit 1: the USB port has power, bit 2: the picture comes over USB), keyboard LEDs u8 |
| `0x82` pong | |
| `0x83` control | 0 held by another client, 1 you hold it, 2 free, 3 view-only sign-in (control can never be taken) |
| `0x84` update | phase u8 (0 receiving, 1 checking, 2 restarting, 3 failed), percent u8 |
| `0x86` USB screen | revision u32, flags u8 (bit 0 on, bit 1 OS Services connected, bit 2 the screen is larger than the size granted), the pairing fingerprint OS Services shows (23 ASCII bytes, 8 hex pairs), the chosen screen's name (length u16, then the name), then each screen the target offers (length u16, then the name) |

Input from a client that does not hold control is ignored. The console pings
every 2.5 s.

### `/video`: frames

The first message from the client subscribes: `0x01` for the picture, or
`0x02` for the screen as characters (JSON text frames). Any later message asks for a keyframe.

After a picture subscription the device sends `0x85` once. A client that has seen it can send `0x09` for each frame it has shown, and the device then keeps at most 2 frames (6 on H.264) ahead of those acks instead of filling the network buffer. A client that never acks gets every frame as before.

Every picture frame is a 12-byte header and the payload:

| Bytes | |
|---|---|
| 0 | `'K'` |
| 1 | payload: 1 JPEG, 2 H.264 Annex-B |
| 2..3 | width |
| 4..5 | height |
| 6..9 | sequence number, so a client sees what it missed |
| 10..11 | low 16 bits of the device's milliseconds since boot |

### `/audio`: the target's sound

For a client that gets its picture over `/video`; over WebRTC the sound comes
with the video. `0x01` subscribes. The device then sends one Opus packet a
message, 20 ms of 48 kHz stereo:

| Bytes | |
|---|---|
| 0 | `0x03` |
| 1 | 1 on the first packet after a gap, else 0 |
| 2..5 | timestamp, in 48 kHz samples |
| 6.. | the Opus packet |

### `/serial`: the target's serial console

`0x01` subscribes; `0x02` followed by bytes types them. The device answers
with raw bytes from the target, starting with what is still in its 64 KB
buffer.

## Driving it from an AI agent

### MCP on the device: `/mcp`

The device speaks MCP itself, so an agent such as Claude Code connects to it
with no program in between. It is MCP's Streamable HTTP transport in its
plain form: each `POST /mcp` carries one JSON-RPC message and gets one JSON
answer (202 for a notification). `GET /mcp` answers 405: there is no event
stream.

It needs the agent API on (Settings &rarr; Security), and then one of:

- the **agent token**, as `Authorization: Bearer <token>`. Make it in Settings
  &rarr; Security &rarr; Agent token, or with `POST /api/v1/auth/agent-token
  {"input":true,"power":false}`, which answers `{"token":"..."}` once.
  `GET` says whether one exists and what it may do, `DELETE` revokes it.
  It reaches `/mcp` and nothing else.
- a console session cookie, which may do everything.

The tools:

| Tool | Needs |
|---|---|
| `read_screen`, `screenshot`, `wait_for_screen_text`, `device_status`, `list_virtual_media` | the token |
| `press_key`, `type_text`, `click`, `move_pointer`, `select_profile`, `select_virtual_media` | input |
| `power` (`click`, `hold`, `reset`, `wake`) | power |

`screenshot` takes an optional area, `x`, `y`, `width` and `height`, each a
part of the screen from 0 to 1. The area comes at the screen's full
resolution, rounded out to 16 pixels, so a model can look at the whole screen
first and then read small text in one corner.

`select_virtual_media` takes `image`: a file on the card as
`list_virtual_media` names it, `rescue`, or `none` to take the medium out. Or
`url` instead: an http(s) link the drive reads with Range requests, as
`msc_image` `@url` does.

A tool the token may not use is not listed and not run. With Claude Code:

```sh
claude mcp add --transport http espkvm https://espkvm.tail1234.ts.net/mcp \
  --header "Authorization: Bearer <token>"
```

The client checks the certificate, so the Tailscale name is the easy address:
the device has a Let's Encrypt certificate for it (Settings &rarr; Security
&rarr; Device certificate). On the local network the client has to be given
the device's CA, `/cert.pem`, first.

A browser that sends `Origin` has to come from the device itself.

### The skill

A skill that teaches an agent the whole API, traps included, is in
[espkvm/skills](https://github.com/espkvm/skills).

The MCP server that ran on your computer, [espkvm/mcp](https://github.com/espkvm/mcp),
is deprecated: it still works with firmware older than 0.98.0, and gets no new
tools.
