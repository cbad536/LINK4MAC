# LINK4MAC: specification (draft)

*LiNK500MP MK2 on macOS over Bluetooth only: CAT, the hands-free audio hold, and receive-rate conversion in one Mac-side program. The Link500 is in mode 3 (Bluetooth CAT + audio). The Link500 firmware can't be changed, so everything here runs on the Mac.*

Requirement IDs (L-, C-, A-, R-, T-, S-, X-, D-) are for reference in discussion and tests. Items marked **open** are undecided.

## 1. Purpose
Give any number of macOS radio programs (rigctld and the programs on it, the data2g modem, JS8Call, Ragtime and others) a stable way to use the Link500 over Bluetooth:
- **CAT:** a serial port that keeps working across Bluetooth link losses, without depending on `/dev/cu.LiNK500MP`.
- **Audio:** hands-free (HFP) held up for the whole session, so receive and transmit audio stay at 16 kHz in both directions.
- **Receive audio at the rate each program needs.** For example, JS8Call (like the rest of the WSJT-X family) reads 48 kHz. The rate is converted with the macOS converter, and the result appears as LINK4MAC's own input device. There is no LadioCast and no BlackHole.
- **Status:** one place to see whether the link, CAT and audio are alive, plus events other programs can act on.

## 2. Background
These are the observations each part is built on. The run counts are in LINK500-BLUETOOTH-HANDOFF.md.
1. **`/dev/cu.LiNK500MP` goes stale after a link loss.** After the Link500 reconnects, opening the port sends no RFCOMM connect, and CAT stays dead until a re-pair.
   - Separately, a re-pair once saved no serial port, and after a reboot `/dev/cu.LiNK500MP` didn't exist.
2. **A fresh RFCOMM channel opened through IOBluetooth works after a reconnect.** It worked in 4 of 4 link losses, with no re-pair.
3. **HFP stays up only while some program has the LiNK500MP input open.**
   - Releasing HFP has been followed by dead CAT on `/dev/cu`, and once by the whole link dropping.
   - With the input held open, the audio came back by itself after a radio power cycle (2 runs).
4. **macOS presents HFP as two CoreAudio devices with the same name, "LiNK500MP".**
   - The input-only device has UID `<BD_ADDR with dashes>:input`, and the output-only device `…:output`.
   - Both run at 16 kHz mono while HFP is up.
5. **macOS doesn't convert the sample rate on input.**
   - An AUHAL input set to 48 kHz or 44.1 kHz on the LiNK500MP input fails every read with -10863 and returns no samples. At 16 kHz (or 8 kHz) it reads fine.
   - JS8Call asks for 48 kHz and gets nothing.
6. **macOS does convert on output.** Playing at 48 kHz to the 16 kHz LiNK500MP output works; JS8Call's transmit audio is heard.
7. **After a link loss, the client programs are left with stale state.**
   - rigctld answered `f` but returned `RPRT -8` on `t` and `m`.
   - The data2g modem logged "audio device stopped".
   - Both needed a restart (2 runs).

## 3. Scope

**In scope:**
- CAT through a pty;
- the HFP hold;
- receive conversion from 16 kHz to the rate the client needs, with the macOS converter, presented as LINK4MAC's own input device, "LINK4MACrx";
- link and health monitoring;
- events;
- a command-line tool and a LaunchAgent.

**Only LiNK500 devices (L-1):** LINK4MAC talks only to a LiNK500 in one of its variants: LiNK500, LiNK500MP, MK2, MK3.
- **Which devices count:** a device counts only if its Bluetooth name starts with "LiNK500" (case-insensitive) and its SDP record lists both SerialPort and Handsfree.
- **Startup check:** LINK4MAC checks the configured address against this every time it starts. If the device doesn't qualify, LINK4MAC refuses to run against it and says why.
- **Never touches other Bluetooth devices:** no pages, connects, RFCOMM channels, SDP queries or disconnects to any other device, including other paired devices. It doesn't scan for devices.
- **Never touches other audio devices:** it opens only the LiNK500's own input and output (by their UIDs, which start with the LiNK500's address) and its own LINK4MACrx/LINK4MACtx pairs.
- **No other serial ports:** it opens no serial port other than its own RFCOMM channel to the LiNK500, and never `usbserial-*` (see below).

**Out of scope:**
- **PTT and keying.** LINK4MAC never sends commands to the radio itself; CAT bytes only pass through from clients. The one exception is `link4mac probe`, which sends `FA;` (read VFO A) when the user runs it.
- **The Link500's USB ports.** LINK4MAC never opens `usbserial-*`, because opening them keys the radio.
- **Pairing, Forget, toggling Mac Bluetooth, and system settings.** These stay with the user. LINK4MAC can recommend them; it never performs them.
- Running more than one Link500 at a time. The configuration allows for it later.

## 4. Parts

### 4.1 CAT bridge (C-)
- **C-1:** Find the device by BD_ADDR (`IOBluetoothDevice deviceWithAddressString:`), and check it against L-1 before any page or RFCOMM open.
- **C-2:** Find the RFCOMM channel from the cached SDP SerialPort record. Fall back to a configured channel (1 on this unit).
- **C-3:** Create a pty set to raw 9600 8N1, and a fixed symlink to it (default `~/Library/Application Support/LINK4MAC/cat`). Clients open the symlink. The pty and the symlink survive RFCOMM closes and link losses.
- **C-4:** When the baseband is connected and no channel is open, open RFCOMM (`openRFCOMMChannelAsync`). This creates a new DLC each time. Never use `/dev/cu.LiNK500MP`.
  - If the open hasn't completed after 30 s, abandon it and retry.
  - **Abandon means let go:** detach LINK4MAC as the channel's delegate, close it, and release it after a short hold (10 s). A late answer for an abandoned channel is never used.
    - **Why:** an earlier version kept every abandoned open alive. At each later ACL connect, each kept open added one `/dev/null` descriptor to LINK4MAC. After a night with the radio off (about 1,500 pages), LINK4MAC ran out of descriptors at the morning's reconnects: status stopped updating and CAT writes failed. Reproduced once: 18 pages, then +19 descriptors at each of two connects.
    - Releasing a channel with LINK4MAC still its delegate once crashed LINK4MAC on a late callback, so detach first.
  - A healthy open takes about 0.1 s. One case of an open with no answer for 20 s has been seen.
- **C-5:** Copy bytes both ways between the pty and the channel.
  - While the channel is closed, drop bytes written by the client, and count them.
  - Never invent replies.
- **C-6:** When the channel closes or the link drops, mark CAT down, keep the pty, and reopen per C-4 once the baseband is back.
- **C-7:** Never call `closeConnection` on the baseband. LINK4MAC opens and closes its own RFCOMM channel only.
- **C-8: Paging: on.** While the link is down, LINK4MAC pages the Link500 every 15 s until the link is up.
  - **Why:** after a Mac Bluetooth off/on (2 runs), the Link500 didn't connect by itself. One run waited about 95 s with paging off. Both times, a page from the Mac connected within seconds.
  - **Mixed earlier runs, after radio power cycles:**
    - with paging every 15 s, one run had nonstop page timeouts and no stable link;
    - 2 runs had the Mac's page connect, drop after 6 s, and then the Link500 connect by itself and stay up;
    - without paging, reconnects have both succeeded and failed.
  - **Observe the connection behaviour:** log every page, every connect and disconnect with its status code and whether it was incoming or outgoing, how long each link lasted, and the time from power-on (the first connect attempt) to a link that stays up.
  - Paging is a setting (`page: off | interval-seconds`, default 15) so runs with it off can still be compared.
  - Any RFCOMM open made while the link is down also makes the Mac page the device (seen once with paging off), so with paging off LINK4MAC must not open RFCOMM until the Link500 has connected.
- **C-9:** One CAT client at a time on the pty; multiple programs share CAT through rigctld. Log a warning if a second process opens the pty (detect with `lsof` or a pty open count).
- **C-10:** A `probe` command: open RFCOMM, send `FA;`, print the reply, close. This exists today as `--probe`.
- **C-11:** Every RFCOMM open and close is logged once.
  - In today's bridge each one appears twice, possibly from two delegate registrations. Check this when porting.

### 4.2 Audio hold and receive input (A-)
- **A-1:** Open the LiNK500MP input by UID (`<BD_ADDR>:input`, from the L-1 device only), never by name and never as the "default input". Open it at the device's own rate (16 kHz), mono, Float32, through AUHAL or AVAudioEngine.
- **A-2:** Keep the input open for the whole session; this is what holds HFP up. In LINK4MAC, the same reader feeds the receive converter (R-). There is no separate hold process.
- **A-3:** Measure the RMS and peak level each second, and log it at a configurable interval.
  - About -20 dBFS with band noise means audio is flowing; no callbacks, or -160 dBFS, means no samples.
  - bluetoothd's SCO count is not a valid check.
- **A-4:** When the device disappears (link loss), mark audio down and retry opening it by UID every 1–2 s. Reopen as soon as it's back, and check that samples are arriving.
- **A-5: Stalled audio: detect and log only.** If the device is present but no samples arrive for N seconds (default 10), raise an `audio-stalled` event and log it.
  - LINK4MAC takes no corrective action: no disconnect or reconnect from the Mac, and no reopen of its own.
  - **Observe:** whether audio stalls at all, how long it lasts, and what clears it, for example the Link500 reconnecting or an app being restarted. Log each `audio-stalled` and `audio-ok` with the events around it.
- **A-6:** The hold never opens the LiNK500MP output. Only the transmit chain (T-3, T-4) opens it.
- **A-7: Release on exit.** When LINK4MAC quits, stops (`link4mac stop`, `restart`, `remove`) or the Mac shuts down, it releases everything:
  - the hold (closes the LiNK500MP input);
  - the transmit output;
  - the audio worker (D-10), which closes the hidden LINK4MAC devices;
  - the bridge (closes its RFCOMM channel and removes the pty symlink).
  - Releasing HFP has been followed by dead CAT through `/dev/cu` and, once, by the link dropping. So log the link state for a while after the release, and again at the next start.

### 4.3 Receive rate conversion (R-)
No LadioCast and no BlackHole. LINK4MAC converts the sample rate itself with the macOS converter, and presents the result as its own input device.
- **R-0 (required): every client gets the sample rate it needs.** The LiNK500MP input only runs at 16 kHz; LINK4MAC converts from 16 kHz to whatever rate LINK4MACrx is running at.
  - **How LINK4MAC learns the rate:** a CoreAudio device runs at one rate at a time, its nominal sample rate. Either the client sets it, or the user sets it in Audio MIDI Setup. The driver sees every change, LINK4MAC follows it, and the change is logged.
  - **The default is 48 kHz,** which is what JS8Call needs.
  - A client that only sets the rate on its own audio unit, without changing the device's rate, isn't visible to the driver. For those clients, the device has to already be at the right rate.
  - **Apps set the rate only at start-up,** when they open the device. Changing the rate while an app is streaming isn't supported.
  - **A rate change costs a gap.** LINK4MAC restarts its audio worker (D-10) at the new rate; the gap is zeros and is logged (R-5). Gaps while an app starts or stops are acceptable, even if they last longer than 1 s.
- **R-1: The converter.** Convert the 16 kHz mono samples from A-1 to the current LINK4MACrx rate with the macOS converter (D-3), in the main LINK4MAC process. At 16 kHz it only corrects drift.
  - Use the converter's best sample-rate quality setting.
  - Log the converter's input and output formats once at start-up.
- **R-2: The virtual input device.** LINK4MAC installs its own CoreAudio input device, "LINK4MACrx": 2 channels, with the UID `LINK4MACrx`. Clients like JS8Call select it as their input.
  - Rates offered: 8, 16, 22.05, 24, 32, 44.1 and 48 kHz. The default is 48 kHz.
  - macOS offers no way for an ordinary program to create an input device that other programs can open. So this part is an AudioServerPlugIn driver (in `/Library/Audio/Plug-Ins/HAL`), loaded by coreaudiod.
  - Installing it needs admin rights, done by the user, plus a coreaudiod restart.
  - The LINK4MAC program feeds LINK4MACrx through its audio worker (D-10) and a hidden loopback device in the same driver (D-1). The driver only passes on what it's given.
- **R-3:** Put the mono signal on both channels of "LINK4MACrx", so clients set to Mono, Left or Right all get it.
- **R-4: Buffer and clock drift.** Put a ring buffer between the converter and the driver. The Bluetooth input and the driver's own clock drift apart.
  - **Working depth:** target 150 ms, normal range 50–300 ms.
  - **Capacity: 5 s to start** (under 1 MB at 48 kHz mono Float32). It can be set in the configuration. It's meant to be big enough that it never fills.
    - For scale, a 100 ppm clock difference left uncorrected adds about 0.36 s an hour. The ratio correction should keep the depth near its target long before that matters.
    - The driver reads the buffer on its own clock whether or not an app is listening, so a stopped app doesn't make it back up.
  - **Monitor overflows:** count every overflow, with its time and the depth trend leading up to it.
    - `link4mac status` shows the overflow count since start-up, the time of the last one, and the maximum depth seen.
    - The per-minute log line includes the maximum depth for that minute.
    - The data from this monitoring decides whether 5 s is enough, so the size can be changed if overflows happen at all.
  - **Drift is corrected only by adjusting the converter's ratio slightly,** so the converter is the only thing that touches the samples.
  - **Never drop received signal to manage the buffer.** Dropping samples breaks the signal for the decoder.
  - **A full buffer is a fault.** If it ever happens, log it with the depth and the time since start-up, and raise an `rx-overflow` event (`tx-overflow` on the transmit side).
  - Log the buffer depth, the ratio, and any underrun or overflow counts each minute.
- **R-5: No filled-in signal at gaps.** When there are no samples to deliver, the driver delivers zeros for exactly that time. This covers a buffer underrun as well as the LiNK500MP input being down. Signal is never repeated, interpolated or synthesized to cover a gap.
  - Each gap is logged with its start and length, and raises an `rx-gap` event.
  - The driver keeps running through gaps, so clients like JS8Call keep their stream open and never see an error.
- **R-6:** Clients that can open 16 kHz themselves, such as the data2g modem with `--sample-rate 16000`, may still read the LiNK500MP input directly; the hold (A-) is unaffected.
- **R-7: One app at a time.** LINK4MAC is designed for one audio app at a time on LINK4MACrx and LINK4MACtx. There's no support for several apps sharing the devices, and no per-app devices.
  - If a second app opens either device while another has it open, log the event and raise a `second-client` event. The second app isn't blocked.
  - If the rate changes while an app has the device open, log it and raise a `rate-changed` event. The app isn't supposed to do this (R-0); one that does may get zeros until it reopens the device (D-10).

### 4.4 Transmit audio (T-)
- **T-1:** Clients may play directly to the LiNK500MP output, chosen by UID (`…:output`) where the program allows it. macOS converts from their rate (48 kHz in JS8Call). The data2g modem plays at 16 kHz, which was heard on air.
- **T-2:** LINK4MAC also provides a transmit chain for clients that should use it.
- **T-3: The LINK4MACtx device.** A virtual output device, "LINK4MACtx": 2 channels, with the UID `LINK4MACtx`. It offers the same rates as LINK4MACrx (default 48 kHz), follows its own rate the same way (R-0), and is for one app at a time (R-7). It's served by the same driver as LINK4MACrx (R-2).
  - Clients play to LINK4MACtx. LINK4MAC mixes the channels to mono and converts from the LINK4MACtx rate to 16 kHz with the macOS converter.
  - It plays the result to the LiNK500MP output, opened by UID at 16 kHz.
  - The buffer and drift rules are the same as R-4 and R-5, in the opposite direction: drift is corrected by the converter ratio only, the buffer is sized so it never fills, no transmit audio is dropped to manage the buffer, and gaps are zeros, never filled-in signal.
  - **Transmissions are short,** unlikely to reach 1 min continuous. If transmit drift ever causes problems, add an adjustment that runs only while nothing is being transmitted. Only if it comes up.
- **T-4:** The transmit chain only passes audio along; it never keys anything. PTT stays with the client over CAT.
  - **The LiNK500MP output stays open for as long as LINK4MAC runs,** playing zeros whenever no transmit audio is queued.
    - This matches the data2g modem: in the logged session, it opened the LiNK500MP output and input when it started and kept both open until it stopped, about 34 minutes.
    - JS8Call, playing directly, opens the output only while transmitting.
    - Whether keeping the output open changes anything about HFP hasn't been seen to matter. Log the output state with the link events.
- **T-5:** If the LiNK500MP output is gone (link loss), LINK4MACtx keeps accepting audio and discards it, and raises an event.

### 4.5 Supervisor and events (S-)
- **S-1:** Track the state of each part: `link` (baseband up/down), `cat` (channel open/closed), `audio-in` (samples yes/no), `rx48k` (running, or the reason it isn't).
- **S-2:** Register for IOBluetooth connect and disconnect notifications for the device. Log the ACL connects and disconnects with their status codes, and whether each connect was incoming or outgoing.
- **S-3:** Events (written to the log and to subscribers):
  - `link-down` and `link-up`;
  - `cat-open` and `cat-closed`;
  - `audio-ok` and `audio-stalled`;
  - `recovered`: link up, CAT open and audio OK, after a `link-down`.
- **S-4: LINK4MAC never restarts or controls apps.** It publishes events (S-3) in its log and through the status interface (X-4), and that's all.
  - Restarting rigctld or the audio apps after a reconnect stays with the user, or with a separate script the user runs.
- **S-5:** No automatic action against Bluetooth (C-7, C-8, A-5). If the link stays down past N minutes (default 5), raise `link-down-long`, once per outage, and keep paging. The only trigger is time: LINK4MAC can't tell a radio that's off or out of range from a stuck Mac Bluetooth. The suggestion: check that the radio is on and in range; if it is, the link not coming back is a bug, to report as an issue with the information the README asks for. Meanwhile, Mac Bluetooth off and on; if the Link500 still doesn't connect, Forget and re-pair, and say in the issue which one worked. Needing to re-pair is a bug too. `status` shows it until the link is back.
- **S-6:** Prevent idle sleep while the link is up (an IOPMAssertion, the same as `caffeinate -i`).

### 4.6 Interface (X-)
- **X-1: Command line** (`link4mac <command>`):

| Command | What it does |
|---|---|
| `install` | Installs the program, the driver and the login service (X-5), then starts LINK4MAC. Asks for the admin password once, for the driver. |
| `start` | Starts the service. |
| `stop` | Stops the service, and releases the hold, the transmit output and the bridge (A-7). |
| `restart` | `stop`, then `start`. |
| `status` | One line per part, plus the pty path, the LINK4MACrx and LINK4MACtx state, the last event, the buffer depth, the converter ratio and the overflow count. |
| `remove` | Uninstalls everything: the service, the program, the driver (admin password), the CLI, the configuration and the logs. Lists what it will delete and asks for confirmation (`y` to continue) before deleting anything. |
| `help` | Lists these commands with a one-line description each. Running `link4mac` with no command, an unknown command, `-h` or `--help` shows the same text. |

  - Diagnostics, also listed in `help`: `probe` (open RFCOMM, send `FA;`, print the reply) and `log` (follow the log).
- **X-2: Configuration** (`~/Library/Application Support/LINK4MAC/config`):
  - device BD_ADDR, the RFCOMM channel override, the pty link path;
    - `link4mac install` looks only at already-paired devices, and offers only those that pass L-1. If there's exactly one, it uses it. If there are several, it lists them and asks. If there are none, it stops and says so. It never scans, pages or pairs.
  - the paging setting;
  - log levels, and the stall and `link-down-long` timeouts.
- **X-3: Logs:** one file, `~/Library/Application Support/LINK4MAC/link4mac.log`, with a timestamp and a part tag per line (`cat`, `audio`, `rx48k`, `link`). Rotated by size.
- **X-4: Status for other programs:** a small Unix socket or a JSON status file that clients can poll or subscribe to.
- **X-5: Packaging and start-up:**
  - **The program:** `~/Applications/LINK4MAC.app`, an ad-hoc signed app bundle, needed for the Bluetooth and microphone permissions. It runs as the user.
  - **The driver:** `LINK4MAC.driver` in `/Library/Audio/Plug-Ins/HAL`. Installing it needs admin rights and a coreaudiod restart.
  - **The CLI:** `link4mac`, in `/usr/local/bin` (or `~/bin` if that isn't writable).
  - **Runs after every reboot:** a LaunchAgent (`~/Library/LaunchAgents/io.github.cbad536.link4mac.plist`, label `io.github.cbad536.link4mac`, RunAtLoad) starts LINK4MAC when the user logs in.
    - Bluetooth audio and the microphone permission need a logged-in user, so with automatic login it starts unattended after a reboot.
    - launchd restarts it only after a crash (KeepAlive with Crashed true; a clean exit or a refusal to run, such as a missing Link500, isn't restarted). `link4mac stop` unloads it, so it stays stopped until `start`, or the next login.
    - `link4mac install` takes the program and the driver from a built source folder (the one `install.sh` builds, or a clone). The installed `link4mac` has no source, so updating means running `install.sh` again.
    - The driver is copied, and coreaudiod restarted, only when the built driver differs from the installed one.
- **X-6: Download and install from GitHub:** the whole project lives in one GitHub repository and is managed there (issues, releases). This will be set up later.
  - Install with one command from the README, for example `curl -fsSL <repo>/install.sh | bash`. The script:
    - checks for the Xcode Command Line Tools (and offers `xcode-select --install`);
    - downloads the source (`git clone`, or the tarball of the main branch);
    - builds it (D-8);
    - runs `link4mac install`.
  - There are no prebuilt releases; it's always built from source on the user's Mac (D-8).
- **X-7: Documentation:** everything a user needs is in `README.md` in the repository, kept concise:
  - what LINK4MAC does;
  - requirements (macOS version, a paired Link500 in mode 3);
  - install, the commands (the same text as `link4mac help`), and remove;
    - under install: the user approves Bluetooth and Microphone access for LINK4MAC when macOS asks during install. Keep this for each permission the finished program still needs.
  - device setup for each app (section 5);
  - troubleshooting, kept short.
  - The design detail stays in this spec, also in the repository.

- **X-8: Install must not disturb the rest of the system:**
  - **Only its own files.** LINK4MAC installs only its own files, at fixed paths:
    - the app bundle;
    - `LINK4MAC.driver`;
    - the `link4mac` CLI;
    - the LaunchAgent;
    - `~/Library/Application Support/LINK4MAC` and its logs.
    It records every path it creates in a manifest (`~/Library/Application Support/LINK4MAC/manifest`). It never overwrites a file it didn't create.
  - **No system changes.** It never changes:
    - Bluetooth pairing or Bluetooth preferences;
    - other audio drivers or devices;
    - the default input or output device;
    - other devices' sample rates or volumes;
    - other apps' settings;
    - privacy permissions (TCC), beyond macOS's own prompts for LINK4MAC;
    - SIP or security settings.
  - **No kernel extension, system extension or root daemon.** The only part that runs with system privileges is the audio driver, which coreaudiod loads. It uses its own bundle ID and its own device UIDs (`LINK4MACrx`, `LINK4MACtx`, and the hidden pair), so it can't clash with other drivers.
  - **The driver must fail safe.** If it can't run, its devices disappear or deliver zeros; it must never stall or crash coreaudiod. If LINK4MAC isn't running, the driver's devices deliver zeros and accept and discard audio.
  - **The audio service restart is announced.** Installing or removing the driver needs a coreaudiod restart, which interrupts audio in every app for a moment. `install` and `remove` say so, ask the user to close audio apps, and wait for confirmation before restarting it.
  - **Install is safe to repeat and to interrupt.** Running it twice is harmless. If it fails partway, it removes what it added.
- **X-9: Removal is easy and leaves no trace:**
  - **One command:** `link4mac remove`. It shows the manifest and asks for confirmation (X-1).
  - **Order:** stop LINK4MAC and release the link (A-7); unload the LaunchAgent; delete the driver and restart coreaudiod; delete the app, the CLI and the support folder.
  - **No reboot is needed,** and no other app or setting is affected. An app that had LINK4MACrx or LINK4MACtx selected falls back to macOS's default device, the same as when any audio device is unplugged.
  - **It works on a partial install,** and a second run is harmless.
  - **It removes LINK4MAC's own files only,** and lists anything it couldn't remove.
  - The Link500 pairing is left as it is.
  - The README gives the same removal steps by hand, for use if the CLI is missing.

### 4.7 Driver and build design (D-)
- **D-1: Hidden loopback pairs.** One AudioServerPlugIn driver, `LINK4MAC.driver`, provides four devices:

| Device | Seen by apps | Direction | Paired with |
|---|---|---|---|
| LINK4MACrx | yes | input | LINK4MACrx-feed |
| LINK4MACrx-feed | no (hidden) | output | LINK4MACrx |
| LINK4MACtx | yes | output | LINK4MACtx-tap |
| LINK4MACtx-tap | no (hidden) | input | LINK4MACtx |

  - **Receive:** LINK4MAC plays into LINK4MACrx-feed, and the driver loops it to LINK4MACrx.
  - **Transmit:** apps play into LINK4MACtx; the driver loops it to LINK4MACtx-tap, which LINK4MAC reads.
  - The hidden devices are marked hidden (`kAudioDevicePropertyIsHidden`), and LINK4MAC opens them by UID.
  - The loop happens inside the driver's own process, so there is no messaging between the driver and the program, and no root helper.
  - Some apps may still list hidden devices. Log any app found doing so, and keep this design.
- **D-2: Clock.** Each pair shares one clock, kept by the driver at the pair's nominal rate (host-time based, as in Apple's NullAudio sample). There's no drift inside a pair. The only drift is between the Bluetooth clock and the driver's clock, and LINK4MAC handles it (R-4).
- **D-3: Converter.** Apple's Varispeed audio unit (`kAudioUnitSubType_Varispeed`) at its highest quality. Its playback rate is adjusted in small steps for drift correction (R-4). Plain AudioConverter is the fallback; its ratio is fixed once it's set up.
- **D-4: Following the app's rate.** Both devices in a pair share one nominal rate. When it changes on either pair, the audio worker exits; LINK4MAC sets up its converters for the new rate and starts a new worker (D-10, R-0).
- **D-5: App count.** The driver counts the apps that have each visible device open (from its add-client and remove-client calls) and publishes the count as a custom device property. LINK4MAC reads it for R-7.
- **D-6: Fail safe.** The driver never blocks in its real-time I/O. If a pair has no data, it delivers zeros (R-5, X-8).
- **D-7: Language.** The driver is plain C, starting from Apple's NullAudio sample.
  - The LINK4MAC program is plain C as well, except for a thin Objective-C layer. This layer is needed because IOBluetooth (RFCOMM, connect notifications, paging) has only an Objective-C interface. The existing bridge code (`link500-rfcomm-bridge.m`) can be reused there.
  - CoreAudio, AudioToolbox (Varispeed, AUHAL) and the IOPM assertion are used from C.
- **D-8: Build and signing.**
  - Built from source on the user's Mac with the Xcode Command Line Tools, through `make` or a script called by `link4mac install`.
  - The driver and the app bundle are ad-hoc signed (`codesign -s -`). No Apple Developer account is needed.
  - No prebuilt releases.
- **D-9: License.** MIT (`LICENSE` in the repository). BlackHole (GPL-3) may be read as a reference; no code is copied from it.
- **D-10: Audio worker process.** The hidden LINK4MAC devices are opened only by a separate worker process, `LINK4MAC worker` (the same program), which LINK4MAC starts and restarts.
  - **Why:** in testing, a process that had a LINK4MAC device open when that pair's rate changed kept running at the old rate, and the loop delivered zeros. This held even when the process closed and reopened the device, with or without a 2 s wait. A new process worked at once. BlackHole didn't show this in the same test, so it's a fault in this driver that hasn't been found; the worker avoids it. (One run of each case.)
  - **The split:**
    - The main LINK4MAC process keeps everything that must stay up: the CAT bridge, the LiNK500MP input (the hold), the LiNK500MP output, and both converters with their drift control.
    - The worker plays the converted receive audio to LINK4MACrx-feed, and reads LINK4MACtx-tap. It does no conversion.
    - They share two ring buffers in a shared-memory file in the support folder (`audio.shm`): receive at the LINK4MACrx rate, transmit at the LINK4MACtx rate. These are the R-4 buffers, with the same capacity, target and rules.
  - **Restarts:** the worker exits when either pair's rate changes, when the LINK4MAC devices go away, or when LINK4MAC goes away. LINK4MAC then resets the converters and buffers and starts a new worker. It also restarts a worker that has stopped responding for 5 s.
    - One worker serves both pairs, so a change on either pair briefly interrupts both. That's acceptable.
    - A restart never touches Bluetooth, CAT or the hold.
  - **Cost:** a gap of zeros on each restart, logged as usual (R-5). Seen at up to about 1 s, because LINK4MAC checks the worker once a second; longer gaps at an app's start or stop are acceptable (R-0).

## 5. How clients connect
| Client | CAT | RX audio | TX audio |
|---|---|---|---|
| rigctld (model 2050) | LINK4MAC pty, 9600 | none | none |
| data2g modem | through rigctld | LiNK500MP input at 16 kHz (`--sample-rate 16000`), or LINK4MACrx | LiNK500MP output at 16 kHz, or LINK4MACtx |
| JS8Call | Hamlib NET rigctl → rigctld | LINK4MACrx, Mono | LINK4MACtx, or the LiNK500MP output |
| Ragtime | dial through rigctld | through the modem | through the modem |

Run one audio app at a time (R-7). Only one program drives PTT through rigctld at a time.

## 6. Tests
Report each result with the number of runs. Don't name a cause from one or two runs.
During tests, the tester (a person or Claude) may restart apps as needed, for example rigctld, the modem or JS8Call, to simulate what the user would do. LINK4MAC itself still never restarts apps (S-4). Log each manual restart with the events around it, so the run shows what the app needed in order to recover.
The tester may also turn Mac Bluetooth off and on to see the behaviour (`radio/attic/btpower off|on|cycle SECONDS`; it uses IOBluetooth's controller-power calls and needs no sudo). Log each toggle with the events around it. LINK4MAC itself never toggles Bluetooth (S-5). Forget and re-pair stay with the user.
1. **Start-up** with the Link500 connected: CAT `f/m/t`, an input level around -20 dBFS, JS8Call meter and waterfall live on LINK4MACrx, and transmit heard.
2. **Restarting the clients only** (LINK4MAC stays up): CAT, receive and transmit all still work, with no Bluetooth change.
3. **Radio power cycle with the clients stopped:**
   - log the reconnect timeline: connects, drops, status codes, incoming or outgoing;
   - log the reopen times for `cat` and `audio-in`.
4. **Radio power cycle with the clients running:** the same as 3. Also record:
   - whether each client recovers by itself, or which ones needed a restart by the tester;
   - any `audio-stalled` events, how long each lasted, and what cleared it (A-5).
5. **Radio off for 5 minutes:** the same as 4.
6. **Drift:** run for at least an hour in receive. Report the overflow count (expected 0), the maximum depth, the ratio, and the gaps and underruns, with the run length. Repeat it over several long runs before changing the 5 s capacity.
   - **Transmit isn't drift-tested.** Transmissions are short: never an hour, and unlikely to reach 1 min continuous. Test transmit drift only if transmit problems come up (see T-3).
7. **Without `/dev/cu.LiNK500MP`** (no saved serial port): CAT still works through C-.
8. **Connection behaviour (C-8):** in tests 3–5, with paging on, record the reconnect timeline for every run, including which connects were the Mac's pages and which were incoming from the Link500. Also cover a Mac Bluetooth off/on. Runs with paging off can be added for comparison.
9. **Stop and release (A-7):** quit LINK4MAC with the Link500 connected. Log the link state for a few minutes after the release, then start again and check CAT and audio.
10. **Install and remove (X-8, X-9):**
    - **Before install,** snapshot: the audio device list with each device's rate, the default input and output, the Bluetooth device list and its pairing state, and the LaunchAgents and HAL plug-in folders.
    - **After install:** the only differences are LINK4MAC's own devices and files.
    - **After remove:** the snapshot matches the one taken before install, and coreaudiod and bluetoothd are running normally.
    - Repeat several install/remove cycles, including an interrupted install and a second remove.
11. **Rate set when an app opens a device (R-0, D-10):** run only once an app that uses a rate other than 48 kHz is in use; until then this test isn't needed. With LINK4MAC running and no app open, set LINK4MACrx to each offered rate, and LINK4MACtx to several, then open the device as an app would at start-up. Each rate delivers audio (receive: the radio's audio; transmit: a test tone looped to LINK4MACtx-tap), and the link, CAT and the hold aren't interrupted. Record the gap at each change. Changing the rate while an app is streaming isn't tested (not supported, R-0).
12. **Only LiNK500 devices (L-1):**
    - With other Bluetooth devices paired and connected (headphones, keyboard), run LINK4MAC through link losses and paging. The bluetoothd log shows no pages, connects or RFCOMM/SDP traffic from LINK4MAC to any device but the LiNK500, and the other devices' connections are unaffected.
    - Configure a non-LiNK500 address: LINK4MAC refuses to start.

## 7. Starting points in this repository
- `radio/rfcomm-bridge/link500-rfcomm-bridge.m`: the CAT bridge (C-1 to C-10).
- `radio/link500-hfp.js`: the current hold. It opens the default input with AVAudioRecorder; A-1 replaces that with opening by UID.
- `radio/auhal-probe/auhal-probe.m`: AUHAL input by UID with a chosen client format. It's the starting point for A-1, and it shows that 48 kHz input on the LiNK500MP fails.
- Apple's AudioServerPlugIn sample code (the "NullAudio" driver): a starting point for the LINK4MACrx/LINK4MACtx driver (D-1, D-7).
- `radio/restart-500mp-keephold.sh`: a client restart the user can run after a reconnect. LINK4MAC doesn't call it (S-4).

## 8. Decisions and open questions
**Decided:**
1. **Paging on,** every 15 s while the link is down; observe and log the connection behaviour (C-8).
2. **No Mac-side disconnect or reconnect for stalled audio.** Observe whether audio stalls and what clears it, such as an app restart (A-5).
3. **Release the hold and the bridge** when LINK4MAC quits, stops or the Mac shuts down (A-7).
4. **Keep the LiNK500MP output open** while LINK4MAC runs, as the data2g modem does (T-4).
5. **LINK4MAC never restarts apps.** Events only (S-4).
6. **One audio app at a time** (R-7).
7. **The buffer starts at 5 s;** monitor overflows (R-4).
8. **Install doesn't disturb other systems, and removal is easy and clean** (X-8, X-9).
9. **GitHub and the README:** the whole project is in one GitHub repository; the README holds all the user instructions, kept concise. The CLI covers install (including running at login), start, stop, restart, status, remove (with confirmation) and help (X-1, X-6, X-7).
10. **Driver and build** (D-): hidden loopback pairs, plain C (with a thin Objective-C layer for IOBluetooth), ad-hoc signed and built from source, MIT license.
11. **Only LiNK500 devices:** LINK4MAC talks to no Bluetooth, audio or serial device other than a LiNK500 variant (L-1).
12. **Audio worker** (D-10): the hidden LINK4MAC devices are opened by a worker process that LINK4MAC restarts after each rate change. Apps set the rate only at start-up (R-0). Gaps at an app's start or stop, and transmit restarting along with receive, are acceptable.
13. **Rate tests wait for an app that needs them:** the apps in use run at 48 kHz, so other rates are tested only once an app uses them (test 11).
14. **Transmit drift:** no hour-long transmit test; transmissions are short. A transmit adjustment, made only while not transmitting, is added only if problems come up (T-3, test 6).

**Open:** none at present.
