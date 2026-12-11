# LINK4MAC

Program and audio handler for the LiNK500MP MK2 and macOS. It ensures Bluetooth reconnects after a lost connection, without the need to re-pair in Bluetooth settings.

Use a LiNK500MP MK2 (Lab599 TX-500MP) over Bluetooth only on macOS, for CAT, receive and transmit audio. The Link500 must be in mode 3 (Bluetooth CAT + audio).

> **Alpha testing.** Ready for others to try and report back. You build it from source and run it from a terminal; the installer and the `link4mac` command are not written yet. The design is in [SPEC.md](SPEC.md).

## Workflow
This project uses spec-driven design. People open issues for bugs, new features, and additions or changes to the spec; Claude handles the rest: updating [SPEC.md](SPEC.md), the code and the tests. Pull requests are not accepted at this time.

## What it does
- **CAT:** a serial port at `~/Library/Application Support/LINK4MAC/cat` that keeps working after Bluetooth drops and reconnects. Point rigctld at it.
- **Audio:** keeps the Link500's hands-free audio up for the whole session.
- **LINK4MACrx / LINK4MACtx:** audio devices that convert the Link500's 16 kHz audio to and from the rate your app uses. JS8Call, for example, uses 48 kHz.
- When the link drops, it pages the Link500 until it's back. It never restarts your apps, and it never keys the radio.

## Tested so far
On one station (MacBook Air M1, macOS 14.6.1):
- JS8Call and Ragtime (data2g modem) receive and transmit through LINK4MACrx and LINK4MACtx.
- Recovery without re-pairing after radio power cycles (about 1 min, and close to 2 h off) and a Mac Bluetooth off/on. After the power cycles, rigctld and the apps carried on without a restart.

## Requirements
- macOS 14 (developed on macOS 14.6.1, Apple silicon).
- Xcode Command Line Tools (`xcode-select --install`).
- The Link500 paired with the Mac.
- An admin password, for installing the audio driver.

## Try it (alpha)
1. **Build:**
   ```bash
   git clone https://github.com/cbad536/LINK4MAC.git
   ```
   ```bash
   cd LINK4MAC && driver/build.sh && src/build.sh
   ```
   Optional: `tests/run-driver-test.sh` checks the driver without installing it.
2. **Install the audio driver.** Restarting the audio service interrupts audio in all apps for a moment:
   ```bash
   sudo cp -R build/LINK4MAC.driver /Library/Audio/Plug-Ins/HAL/ && sudo killall coreaudiod
   ```
   LINK4MACrx and LINK4MACtx then show up in Audio MIDI Setup.
3. **Name your Link500.** Find its address, then write it to the config file (replace the `XX`s):
   ```bash
   build/LINK4MAC.app/Contents/MacOS/LINK4MAC list
   ```
   ```bash
   mkdir -p ~/Library/Application\ Support/LINK4MAC && echo "addr = XX:XX:XX:XX:XX:XX" > ~/Library/Application\ Support/LINK4MAC/config
   ```
4. **Run it** in its own terminal window, and leave it running:
   ```bash
   build/LINK4MAC.app/Contents/MacOS/LINK4MAC run
   ```
   On the first run, allow Bluetooth and Microphone access when macOS asks. Ctrl-C stops it and releases the Link500.
5. **Check it** from another terminal:
   ```bash
   build/LINK4MAC.app/Contents/MacOS/LINK4MAC status
   ```
6. Start rigctld and your app as below.

## Commands
Run as `build/LINK4MAC.app/Contents/MacOS/LINK4MAC <command>`:
```
run          run LINK4MAC in the foreground (Ctrl-C to stop)
status       link, CAT, audio and buffer state
probe        test CAT: send FA; and print the reply (stop LINK4MAC first)
list         paired Bluetooth devices and their addresses
check ADDR   check that an address is a usable Link500
```
Planned: an installer, a `link4mac` command (install, start, stop, restart, remove, log) and a login service.

## Set up your apps
Run one audio app at a time.

| App | CAT | Input | Output |
|---|---|---|---|
| rigctld | `rigctld -m 2050 -r "$HOME/Library/Application Support/LINK4MAC/cat" -s 9600 -t 4532` | – | – |
| JS8Call | Hamlib NET rigctl, `127.0.0.1:4532`, PTT CAT | LINK4MACrx, Mono | LINK4MACtx |
| data2g modem | `--rig-model 2 --rig-device 127.0.0.1:4532 --ptt-method cat` | `--input-device LINK4MACrx` | `--output-device LINK4MACtx` |

Only one program should drive PTT through rigctld. Restart rigctld whenever you restart LINK4MAC: the CAT port keeps its path, but it's a new port.

## Troubleshooting
- **Check first:** run `status`.
- **The link doesn't come back:** check that the radio is on and in range. If it is, turn Mac Bluetooth off and on. If the Link500 still doesn't connect, remove it in Bluetooth settings and pair it again. After 5 minutes down, `status` shows `LINK DOWN LONG` with this advice.
- **CAT doesn't answer:** check that `status` shows CAT open, then restart rigctld.
- **No receive audio in your app:** check that the input is LINK4MACrx, and that `status` shows audio coming in. If the app reports that its audio device stopped, restart the app.
- **Log:** `~/Library/Application Support/LINK4MAC/link4mac.log`.

## Report
Open an issue on this repository with:
- what you did and what you saw;
- the output of `status`;
- the log around the time of the problem;
- your Mac model and macOS version, and the apps you were using.

## Remove
Stop LINK4MAC (Ctrl-C), then:
```bash
sudo rm -rf /Library/Audio/Plug-Ins/HAL/LINK4MAC.driver && sudo killall coreaudiod
```
```bash
rm -rf "$HOME/Library/Application Support/LINK4MAC"
```
Then delete your LINK4MAC folder. No reboot is needed, and the Link500 pairing is left as it is.

## License
MIT. See [LICENSE](LICENSE).
