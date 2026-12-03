# A WebSocket server in the host simulator

The host simulator can serve the FM-1 as a MIDI port on the network: a page (a synth, a controller, a test) opens a
WebSocket, plays the simulated FM-1 as if it were plugged into its USB port, and hears what it plays. It is the
network's answer to the browser emulator's `port` part ([web/emu/parts/port.js](../web/emu/parts/port.js)), which
offers an emulated FM-1 to other pages of the same origin over a `BroadcastChannel`; this one reaches another machine,
so a phone or a tablet can run the synth while the FM-1 runs the controller.

> **Not the current product path.** This WebSocket server is an earlier/alternative experiment for a page on another
> device over Wi-Fi. The web synth + MIDI looper product uses Chrome's BLE-MIDI (Web Bluetooth/Web MIDI) and a pure
> front end instead; see the fm1web repository (<https://gitee.com/pampa666/fm1web>). This document remains for the wireless
> experiment and its simulator tooling.

Host simulator only for now. The device side is the next step (see [On the FM-1](#on-the-fm-1)): the wire and the
"a page is a computer" mapping are chosen so that the same app, unchanged, can later run against a real FM-1 serving
the same protocol over Wi-Fi. It is deliberately a small subset of WebSocket, not JieLi's whole stack: **MIDI over
WebSocket**, one page on the FM-1, small fixed buffers, no TLS, no JSON, no panel, no `expect` on the device.

## Running it

    tools/build.py APP_DIR --host
    APP_DIR/build/host/NAME_host --ws PORT [SCRIPT|- [OUTDIR]]

`SCRIPT`, if given, runs first (the boot's waits, keys, `sysex`, `expect`), then the app runs in real time until
Ctrl-C. Without one, the app boots and serves at once.

    mkdir -p /tmp/fm1-ws
    template/build/host/template_host --ws 8765 - /tmp/fm1-ws
    # ws: listening on ws://0.0.0.0:8765/ (Ctrl-C ends the run)
    # ws: anyone on this network can play the simulated panel

`FM1B_WS_BIND` is the address to bind. It is every interface (`0.0.0.0`) by default, so a page on a phone or another
machine can reach it; `FM1B_WS_BIND=127.0.0.1` keeps it to this machine (and only this machine can play the simulated
panel). The page connects to the machine's LAN address, for example `ws://192.168.1.23:8765/` (on Linux, `hostname -I`
shows it). On WSL, a Windows-side Chrome/Firefox can use the WSL address; a phone needs Windows' port proxy and a
firewall rule, as any WSL service does.

A page served over `https://` **can** open `ws://<private IP>` in current Chrome/Firefox, under Local Network Access
(see the next section); it still cannot open `ws://<public IP>`, and older browsers block it as mixed content. For a
local page, the simplest development path is still an `http://` server (or `file://` for loopback):

    python3 -m http.server 8000        # then open http://127.0.0.1:8000/your-synth/

The simulator itself is plain `ws://`; it does not do TLS.

## HTTPS pages, Chrome/Firefox, and Local Network Access

A page served over `https://` can open `ws://<private IP>` in current Chrome and Firefox, but it is **not** the old
mixed-content rule: it is a **local network request** gated by Local Network Access (LNA). This is the exact case of a
synth page on GitHub Pages (or any HTTPS site) talking to the simulator/FM-1 at `ws://192.168.x.x:8765`.

What the browsers require (verified against the vendors' documentation, 2026-12):

- **Chrome 147+** applies LNA to WebSockets (LNA shipped by default in Chrome 142; WebSocket/WebTransport followed in
  Chrome 147). A `ws://` URL whose host is a **private or loopback IP literal** (`ws://192.168.1.100:8765`,
  `ws://127.0.0.1:8765`, `ws://[::1]:8765`), `localhost`/`*.localhost`, or a `.local` mDNS host is exempt from mixed
  content blocking; the connection is then gated by the LNA permission prompt. A public hostname that merely resolves
  to a private IP is not exempt by its literal form (Chrome 154 adds a `targetAddressSpace` escape hatch for that;
  using the IP literal avoids the question).
- **Firefox 154+** extends its LNA protections to WebSockets: a page that tries to open a WebSocket to a local device
  asks for permission first. Older Firefox blocks `ws://` from an HTTPS page as mixed content; the
  `network.websocket.allowInsecureFromHTTPS` preference is a testing-only escape hatch, not a product answer.
- **The page must be a secure context (`https://`).** In an insecure (`http://`) top-level context Chrome's LNA
  permission is denied automatically. `http://localhost` / `http://127.0.0.1` are potentially trustworthy and are the
  usual local-development exception, but do not build the product on that.
- **The first request must come from a user gesture.** A click/tap handler that calls `new WebSocket(...)` is what
  opens the permission prompt; a page-load `new WebSocket`, a timer, or a Service Worker/Shared Worker does not get
  the prompt. Keep the `new WebSocket` **synchronous** in the handler: an `await` before it (even a permissions
  query) can consume the transient activation. After the user allows it, the browser remembers the choice for the
  site (until it is reset in the site's permissions); reconnects can then be automatic.
- **A denied permission fails the connection.** Show the state (`navigator.permissions.query({name:"local-network"})`
  or `{name:"loopback-network"}`, where supported) and point the user at the browser's site permissions: Chrome's
  site settings, Firefox's Permissions → "Device apps and services".
- **Only local targets are exempt.** `ws://<public IP>` from an HTTPS page is still blocked; the simulator or FM-1
  must be on the private LAN. If the page must connect without any prompt, serve the page itself over `http://` from
  the same LAN (local to local), or use `wss://` with a certificate the browser trusts; the simulator does not do
  either today.

Practical flow for a page:

```js
// do NOT connect on load: the first connection must be in a user gesture
connectButton.addEventListener("click", () => {
  const ws = new WebSocket("ws://192.168.1.23:8765/");   // the simulator's LAN IP
  ws.binaryType = "arraybuffer";
  ws.onopen = () => { /* ... */ };
});
```

On WSL, a Windows Chrome/Firefox reaches the WSL service at the WSL address; a phone on the LAN needs Windows' port
proxy and a firewall rule for the port, as for any WSL service:

```powershell
# in an elevated PowerShell; <WSL-IP> is `wsl hostname -I` (it changes when WSL restarts)
netsh interface portproxy add v4tov4 listenport=8765 listenaddress=0.0.0.0 connectport=8765 connectaddress=<WSL-IP>
netsh advfirewall firewall add rule name="fm1-base ws" dir=in action=allow protocol=TCP localport=8765
```

If the synth page is inside an iframe, the embedding page has to delegate the local-network permission with a
`Permissions-Policy`, or the prompt is suppressed; opening the synth page as the top-level page is simplest.

Sources: Chrome's [Local Network Access guide](https://developer.chrome.com/docs/modern-web-guidance/guides/security/local-network-access)
and [Chrome 154 release notes](https://chromestatus.com/release-notes/154) (LNA by default in 142, WebSockets in 147,
`targetAddressSpace` in 154), Firefox's [154 release notes](https://www.firefox.com/en-GB/firefox/154.0/releasenotes/)
(LNA for WebSockets), [MDN on Local network access](https://developer.mozilla.org/en-US/docs/Web/Security/Defenses/Local_network_access)
(permissions, secure contexts, mixed-content relaxation), and [MDN's WebSocket security notes](https://developer.mozilla.org/en-US/docs/Web/API/WebSockets_API/Writing_WebSocket_client_applications)
(the older all-or-nothing rule).

## Trying it graphically

The host simulator is headless; the GUI for its WebSocket server is a page. Two pages exist:

### Host simulator + `web/ws`

1. Build and run the host simulator with the server:

       .venv/bin/python tools/build.py template --host
       mkdir -p /tmp/fm1-ws
       template/build/host/template_host --ws 8765 - /tmp/fm1-ws

2. Serve the demo page, from the repository:

       (cd web/ws && python3 -m http.server 8000)

3. Open `http://127.0.0.1:8000/`, click **Connect** (the first connection has to be a click), allow the Local
   Network Access prompt, then play the 27 keys, the buttons and the encoders; the MIDI log shows what the app sends
   back. It can also send MIDI (note on/off C4). The server answers `{"t":"expect",...}` for tests; the demo page does
   not use it.

This is the graphical test of the WS server. The host simulator itself has no window; a script's `shot FILE` saves
its screen (a script given to `--ws` runs before the live loop), but the screen is not live. Use the browser emulator
below when the screen matters.

The automated test, with no browser:

    .venv/bin/python tools/build.py tests/sysex_app --host
    python3 tests/host_ws_test.py template/build/host/template_host tests/sysex_app/build/host/sxtest_host /tmp/ws-test

`tests/run_tests.sh` has the same as its `host-ws` test.

For a phone, open your HTTPS synth page on the same network, point it at `ws://<the simulator's LAN IP>:8765/`, and
press its Connect button; see [HTTPS pages…](#https-pages-chromefirefox-and-local-network-access) and the WSL port
proxy above. The demo page served over plain HTTP on a LAN address is not a secure context, so it is not the phone
path.

### The browser emulator (the graphical FM-1 itself)

The browser emulator is the FM-1 drawn in a page, running the same app as wasm:

    tools/build.py template --web          # needs emcc (Emscripten)
    (cd template/build && python3 -m http.server 8080)
    # http://127.0.0.1:8080/emu/

It is a graphical simulator: screen, keys, encoders, sound, MIDI. It **cannot be the WebSocket server**: a page
cannot listen on a port. Its cross-page MIDI is the `port` part ([web/emu/parts/port.js](../web/emu/parts/port.js)),
a `BroadcastChannel` between pages of the same origin, not a network socket. Use it to test the app's UI, sound and
MIDI, and the host simulator + `web/ws` to test the WS server. (The browser emulator needs a secure context for its
AudioWorklet: `localhost` is one; a phone needs an HTTPS-hosted emulator, not a plain LAN `http://`.)

`tools/build.py --web` needs Emscripten's `emcc`; it is not installed in this checkout, so the command above is the
build to run once it is.

## Mobile clients

The feature is new, and the mobile answer depends on the engine, not only the name:

| Client (2026-12) | HTTPS page → `ws://<private IP>` | What it needs |
| --- | --- | --- |
| **Android Chrome 147+** | yes | LNA site permission prompt, from a user gesture; Chrome 147 (April 2026) covers WebSockets on Android. Android 17+ also has an OS-level local-network permission and Chrome reprompts for it; Chrome 147's Android builds are Android 10+. Older Chrome/Android is blocked. |
| **Android Firefox 154+** | yes | LNA prompt, from a user gesture; on Android 17 (and in the 154 reports) the app also needs the OS **Nearby devices** permission, or local addresses fail. Firefox 154 is August 2026; the Android release notes omitted it while the engine enabled it, so test on a device. |
| **iOS Chrome, iOS Firefox** | no | On iOS every browser is WebKit. Safari/WebKit does not implement LNA (web-platform-dx lists Safari/iOS as not supported), and an HTTPS page's `ws://` is still blocked. Use `wss://`, a page served from the same LAN over HTTP, or a native/USB path. |
| **Older Chrome/Firefox** | no | Mixed content blocks it; Firefox's `network.websocket.allowInsecureFromHTTPS` and Chrome flags are development-only. |
| **Android WebView / embedded** | not assumed | LNA's permission UI may not be present; open the synth page as a top-level browser page. |

Rough reach (StatCounter page-view shares, 2026): mobile Chrome ≈ 68%, mobile Safari ≈ 24%, mobile Firefox
≈ 0.5–0.7% (Firefox mobile is a niche; its desktop share is ≈ 2.5%). So:

- **Android Chrome-only audience**: plain `ws://` + LNA is viable for the large majority; Chrome auto-updates to
  147+, and Android 10+ is the large majority of active devices. Android 17 is still small but its OS permission is
  an extra step to explain.
- **All mobile Chrome/Firefox, including iOS**: not covered by plain `ws://`. iOS eliminates Chrome/Firefox there
  (WebKit), and old Android/Firefox eliminate the rest. Add `wss://` with a trusted certificate, or serve the page
  from the same LAN over HTTP, or keep a USB/Web MIDI/native fallback.

Do not gate on the user agent: use `window.isSecureContext`, attempt the connection from a click, and on failure
show whether the page is HTTPS, whether it is a private/loopback IP, and that the browser must be Chrome 147+ or
Firefox 154+ with the permission allowed. The demo page does a small version of this.

Sources for this table: [Chrome Enterprise release notes for 147](https://support.google.com/chrome/a/answer/10314655)
(Chrome 147 on Android, ChromeOS, Linux, macOS and Windows expands LNA to WebSocket/WebTransport), [the Chromium
Android 17 prompt change](https://chromium.googlesource.com/chromium/src/+/6a6d202a1596821b35195abc88eaca7ee4ae4133),
[Firefox 154 release notes](https://www.firefox.com/en-GB/firefox/154.0/releasenotes/), [Firefox Android bug
2063596](https://bugzilla.mozilla.org/show_bug.cgi?id=2063596) ("nearby devices" permission), [Mozilla's Android 17
answer](https://support.mozilla.org/da/questions/1592955), [web-platform-dx's Local Network Access
support](https://web-platform-dx.github.io/web-features-explorer/features/local-network-access/) (Safari/iOS
unsupported), and [StatCounter's mobile browser
share](https://gs.statcounter.com/browser-market-share/mobile/worldwide).

## The wire

RFC 6455, no extensions, no TLS. Binary frames carry MIDI; text frames carry JSON for the page's hands on the
simulated panel and for tests.

| Direction | Frame | What |
| --- | --- | --- |
| server → page | binary | one whole MIDI message, 1 to 3 bytes; a SysEx frame as one message from `F0` to `F7`; running status made whole |
| server → page | text | `{"t":"hello","app":"TEMPLATE","protocol":1}` when the page connects |
| page → server | binary | MIDI bytes, one or more whole messages: running status, real time inside a SysEx, SysEx whole |
| page → server | text | the JSON below |

MIDI in is the FM-1's **USB port** (`plat_midi_in`, `PORT_USB`); MIDI out is what the app sends to **`TO_USB`**
(`plat_midi_send`, and `plat_sysex_send`'s frames). A page is a computer on the cable. A connecting page is a new USB
connection: `plat_midi_out_link` changes, so an app that greets a computer does so for a page too. MIDI thru works as
it does over USB: what comes in on `PORT_USB` goes out to `TO_USB` if the app sends it.

### The page's hands on the simulated panel

A real FM-1 has keys and encoders; the simulator has a script. These text messages give a page the same hands, so
one browser tab can play the simulated FM-1 while another runs the synth:

| JSON | What |
| --- | --- |
| `{"t":"key","k":7,"down":1,"v":100,"p":0}` | key `k` (0..26, F3..G5) down with velocity `v` and pressure `p`; `"down":0` is up. With `APP_KEY_SENSE` (an app with `APP_TOUCH`) this is the reading the app gets, as `key` in a script |
| `{"t":"keys","mask":128}` | every key at once, bit `k` = key `k` (velocity 100) |
| `{"t":"btn","b":"PLAY","down":1}` | a panel button, by its `plat.h` name (`FX`, `SEL`, ..., `OCT+`) |
| `{"t":"buttons","mask":4}` | every button at once, bit `B_*` |
| `{"t":"enc","e":3,"n":1}` | encoder `e` (0..6, `plat.h` `EN_*`), `n` detents; `"name":"K1"` instead of the index |
| `{"t":"master","v":3000}` | MASTER, 0..4096 |
| `{"t":"midi","d":[144,60,100]}` | a MIDI message as an array, instead of a binary frame |
| `{"t":"expect","what":"note"}` | the app's state as the simulator's `expect` reads it: `{"t":"state","what":"note","value":60,"ok":true}`. The app's own checks (`APP_HOST_EXPECT`) and these platform values: `ms`, `keys`, `buttons`, `master`, `ws_clients`, `midi_out`, `midi_in_usb`, `clocks_out`, `midi_in_from` |
| `{"t":"ping"}` | `{"t":"pong"}` |
| `{"t":"hello"}` | the hello again |

The panel messages and `expect` belong to the simulator, not to the FM-1: they are the script's hands and checks, on
the network. A device's hands are its keys, and a device's firmware does not answer `expect`.

### A page

```js
const ws = new WebSocket("ws://127.0.0.1:8765/");
ws.binaryType = "arraybuffer";
ws.onmessage = (e) => {
  if (typeof e.data === "string") return;        // the hello, and the state answers
  const m = new Uint8Array(e.data);               // one whole MIDI message
  if (m[0] === 0x90) synth.noteOn(m[1], m[2]);
  if (m[0] === 0x80) synth.noteOff(m[1]);
};
ws.onopen = () => {
  // play the simulated FM-1: key 7 down, then up
  ws.send(JSON.stringify({ t: "key", k: 7, down: 1, v: 100 }));
  setTimeout(() => ws.send(JSON.stringify({ t: "key", k: 7, down: 0 })), 300);
};
```

The same page can play MIDI into the FM-1 with `ws.send(new Uint8Array([0x90, 60, 100]))`; an app that listens on
USB (the template plays what comes in) responds as it would to a computer.

## Limits

- **Plain `ws://`, no TLS.** An HTTPS page can still reach a private/loopback IP through Local Network Access (see
  above); `wss://` would only be needed for a public target or a browser without LNA.
- **No authentication.** The server listens on every interface by default, so anyone who can reach the port can play
  the panel and send MIDI; `FM1B_WS_BIND=127.0.0.1` keeps it to this machine.
- **One MIDI stream.** Every page hears every message out, and any page's MIDI goes in; the app's own voice, like the
  template's, is last-note-wins. For two players at once, one FM-1 is not two instruments.
- **Small buffers, on purpose.** The simulator has 4 pages, 2 KiB a message and 8 KiB waiting for a slow page; what
  does not fit is dropped. The device will be smaller: **one page**, the 640 bytes of USB SysEx between `F0` and `F7`,
  and a few KiB of buffers in all. The simulator's numbers are the shape of the device's, not a PC budget.
- **A USB host takes the port.** With `usb_host = true` and a device plugged in, `TO_USB` goes to that device and the
  pages hear nothing (as a computer would). Boot is a device, so a page works from the start.
- **The panel's messages are the simulator's.** A page written for the FM-1 should not depend on them.

## On the FM-1

The FM-1 has no room for JieLi's full WebSocket stacks (NoPoll, Mongoose) beside the app: porting them would cost
flash and RAM for subprotocols, TLS, compression and a general event engine that this use does not need. What the
project needs is one thing: **a page sends MIDI, the FM-1 plays or sends MIDI, the page hears it**. The device
implementation should be that and little else, over lwIP's sockets.

### What to implement (and what not to)

| Needed | Not needed (for now) |
| --- | --- |
| HTTP Upgrade handshake, `Sec-WebSocket-Accept` (SHA-1 + base64) | NoPoll, Mongoose, any general WebSocket library |
| One client, one MIDI stream | several pages, subprotocols, `permessage-deflate` |
| Binary frames, `FIN` set: one whole MIDI message a frame, SysEx whole | fragmentation, continuation frames, text frames, JSON |
| Client frames masked, server frames not; the lengths a MIDI message has | 64-bit lengths, big payloads, a general frame API |
| `ping`/`pong` and `close` (a browser may close; a page left) | extensions, redirects, HTTP files or a web server |
| The MIDI bridge: `plat_midi_in` as `PORT_USB`; `TO_USB` out; SysEx up to 640 bytes | the simulator's panel messages, `expect`, the hello, the demo page |
| Station mode, the IP on the screen | AP mode, mDNS/Bonjour, DHCP server |
| Plain `ws://` | `wss://`/mbedTLS/certificates (add only if a page must be `https`) |

### The resource budget

The FM-1's RAM is the constraint; the radio and the app share it.

- **Wi-Fi on JieLi's stack** (`fm1.toml wifi = true`, `FM1B_WIFI`): JieLi's Wi-Fi libraries and the SDK's lwIP, the
  only fm1-base Wi-Fi path with **TCP**. `net = [...]` builds the app's network code against lwIP; `plat_net_task`
  runs it in a task of its own (8 KiB stack in the current platform).
- **Bluetooth off.** fm1-base already refuses `ble = true` with `wifi = true` (one radio, and JieLi's Bluetooth and
  Wi-Fi libraries together do not fit). A firmware with this server is a Wi-Fi firmware: no Bluetooth MIDI, no
  Bluetooth audio. USB MIDI still works; the FM-1 can be a controller over the cable and over Wi-Fi. If Bluetooth is
  needed later, the two radios cannot both be JieLi's: a different product decision, not a WebSocket one. Drop what
  this firmware does not use, too: `usb_audio_in = false` / `usb_audio_out = false` (both on by default), the
  companion, backup, the mirror, the SD card, the second core. Each is RAM and flash the Wi-Fi stack and the app can
  use.
- **Fixed buffers, one client**:
  - the HTTP request: 512 bytes (enough for the browser's headers), discarded after the handshake;
  - the frame in: 1 KiB (a 640-byte SysEx frame plus its header), the frame out: 1 KiB;
  - a ring from the main loop to the net task for `TO_USB`: 64 USB-MIDI packets (256 bytes), drained by the task;
  - the app's MIDI input ring already exists; the task fills it under `plat_lock` (or its own small lock);
  - no `malloc`; all of it static, a few KiB, in the platform's budget.
- **The net task**: `accept` one client, read frames into the 1 KiB buffer, write the out ring; block with a timeout
  (a few ms) so the out ring drains and a close is noticed. The audio render never runs the network.
- **SysEx**: the device's USB path takes at most 640 bytes between `F0` and `F7` (`felucca-bsp usb.c`); a page's
  frame is offered to `app_sysex` as a USB frame would be, and `plat_sysex_send`'s frames (640 bytes at most) go out
  as one WebSocket message. Longer frames are not a WebSocket problem; they are not a USB one.
- **The platform's side of a page**: incoming bytes go to `plat_midi_in` as `PORT_USB`; outgoing `TO_USB` goes to the
  pages; a connection is a new USB connection (`plat_midi_out_link`); `plat_midi_out_room(TO_USB)` must count a
  connected page as a listener (and the out ring's room), or a sequencer will think no computer is there and hold its
  notes; `plat_midi_in_from` is `TO_USB`. The USB port's non-SysEx services (USB audio, the USB console) are not a
  page; the SysEx ones (the companion's, the mirror's, backup's frames) travel as SysEx does, if the page speaks them.
- **The address the page uses** is the FM-1's real address on the network, not the simulator's `plat_wifi_ip`
  (192.168.1.42, a stand-in): show the address from DHCP on the screen. In the simulator, connect to the host's own
  address.
- **Station mode only.** fm1-base's MODE AP is the own Wi-Fi stack, which has UDP and no TCP; an AP with lwIP would
  be new work and more RAM. The FM-1 joins the same access point as the phone or laptop.
- **No TLS at first.** An HTTPS page connecting to a **private/loopback IP literal** is covered by LNA (Chrome
  147+/Firefox 154+, a user gesture and a permission), so the FM-1 needs no certificate for the normal LAN case.
  `wss://` is only for a public target, a hostname that does not fit LNA's local forms, or a browser too old for LNA;
  that is JieLi's mbedTLS, a certificate and its renewal, more RAM and flash.
- **No mDNS.** The IP is on the screen; typing it into the page's WebSocket URL is enough. Bonjour can come later.

### Order of work

1. Decide the firmware's shape: `wifi = true`, no `ble`, and the app's existing MIDI code. Build it for the FM-1;
   confirm the Wi-Fi stack, lwIP and the app fit (fm1-base's budget checks and the map file say what is left).
2. Add `device/ws.c` (or `device/ws_server.c`) with the table's subset, reusing `host/ws_host.c`'s handshake and frame
   code stripped of the simulator's panel, JSON and `expect`. One client, the buffers above. Note the build: the
   unity build's platform code does not see lwIP's headers today (only the app's `net = [...]` units do), so either
   the platform unit gets `LWIP_INC`/`LWIP_CF` (a small `tools/build.py` change) or the server is a `net` unit with a
   small platform hook for the MIDI queues. Platform code is the smaller design; the build flags are the smaller
   change if the queues are to stay out of the app.
3. Wire it: a task of its own (the platform's, or `plat_net_task`) with the lwIP sockets, the out ring from
   `plat_midi_send`/`plat_sysex_send`, `plat_midi_in` under the lock, `plat_midi_out_link`,
   `plat_midi_out_room`, and the IP on the app's screen.
4. Run the host test as the reference (`tests/host_ws_test.py`); then a phone or laptop page against the real FM-1,
   and measure the RAM and the latency (a page's note round trip).
5. Only then consider `wss://`, mDNS, or a second client, each with its own memory cost.

## Files

- `host/ws_host.c`: the server (RFC 6455, SHA-1/base64, frames, the MIDI bridge, the panel, the live loop), included
  by `host/plat_host.c` for the host only.
- `host/plat_host.c`: `--ws`, the MIDI hooks (`plat_midi_send`, `hsx_keep`), and `hsx_frame` for the frames a page
  sends.
- `tests/host_ws_test.py`: the template and `tests/sysex_app` over a real socket; `tests/run_tests.sh` runs it.
- `web/ws/index.html`: a page with the 27 keys, the panel's buttons and encoders, MASTER and a MIDI log, for trying
  the server (serve it over `http://`, then open `web/ws/`).
- `docs/WS.md`: this.
