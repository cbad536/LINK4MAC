# LINK4MAC

Program and audio handler for the LiNK500MP MK2 and macOS. It ensures Bluetooth reconnects after a lost connection, without the need to re-pair in Bluetooth settings.

Use a LiNK500MP MK2 (Lab599 TX-500MP) over Bluetooth only on macOS, for CAT, receive and transmit audio. The Link500 must be in mode 3 (Bluetooth CAT + audio).

> **Alpha testing.** Ready for others to try and report back. The design is in [SPEC.md](SPEC.md).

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

On the same Mac after an upgrade to macOS 27.2.1:
- JS8Call completed contacts, and Ragtime (data2g modem) sent and received, through LINK4MACrx and LINK4MACtx. CAT worked through rigctld.

## Requirements
- macOS 14 (developed on macOS 14.6.1, Apple silicon).
- Xcode Command Line Tools. The installer offers to install them.
- The Link500 paired with the Mac, in mode 3.
- An admin password, needed once, for the audio driver.

## Install
```bash
curl -fsSL https://raw.githubusercontent.com/cbad536/LINK4MAC/main/install.sh | bash
```
This downloads the source, builds it, installs it, and starts LINK4MAC. It then starts by itself at every login.
- **Runs in the background:** LINK4MAC has no window or Dock icon. While it runs it holds the Link500's Bluetooth link and audio; `link4mac stop` releases them, and `link4mac status` shows what it's doing.
- **From a clone:** `bash install.sh` in the LINK4MAC folder builds and installs that folder.
- **Audio interruption:** installing the driver restarts the Mac's audio service, which interrupts audio in all apps for a moment. The installer asks before it does this, and skips it when the driver hasn't changed.
- **Permissions:** during install, approve Bluetooth and Microphone access for LINK4MAC when macOS asks.
- **The `link4mac` command** goes in `/usr/local/bin`, or `~/bin` if that isn't writable. Add that folder to your PATH if the installer says so.
- **Update:** run the install command again.

## Commands
```
link4mac install    install and start; start at every login
link4mac start      start LINK4MAC
link4mac stop       stop LINK4MAC and release the Link500
link4mac restart    stop, then start
link4mac status     link, CAT, audio and buffer state
link4mac remove     uninstall everything (asks first)
link4mac help       show this list (also -h, --help)
link4mac probe      test CAT: send FA; and print the reply; it should respond with the frequency (stop LINK4MAC first)
link4mac log        follow the log
```
`link4mac install` needs a built source folder, so run it through the install command above.

## Set up your apps
Run one audio app at a time.

| App | CAT | Input | Output |
|---|---|---|---|
| rigctld | `rigctld -m 2050 -r "$HOME/Library/Application Support/LINK4MAC/cat" -s 9600 -t 4532` | – | – |
| JS8Call | Hamlib NET rigctl, `127.0.0.1:4532`, PTT CAT | LINK4MACrx, Mono | LINK4MACtx |
| data2g modem | `--rig-model 2 --rig-device 127.0.0.1:4532 --ptt-method cat` | `--input-device LINK4MACrx` | `--output-device LINK4MACtx` |

Only one program should drive PTT through rigctld. Restart rigctld whenever you restart LINK4MAC: the CAT port keeps its path, but it's a new port.

## Troubleshooting
- **Check first:** run `link4mac status`.
- **The link doesn't come back:** check that the radio is on and in range. If it is, that's a bug: open an issue with everything listed under [Report](#report). After 5 minutes down, `status` shows `LINK DOWN LONG`.
  - To get going meanwhile, turn Mac Bluetooth off and on. If the Link500 still doesn't connect, remove it in Bluetooth settings and pair it again. Say in the issue which one worked: needing to re-pair is a bug too.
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
```bash
link4mac remove
```
It lists everything it will delete and asks before deleting anything. It restarts the Mac's audio service, so audio stops in all apps for a moment. No reboot is needed, and the Link500 pairing is left as it is.

**By hand,** if the `link4mac` command is missing:
```bash
launchctl bootout gui/$(id -u)/io.github.cbad536.link4mac
```
```bash
rm -f ~/Library/LaunchAgents/io.github.cbad536.link4mac.plist
```
```bash
sudo rm -rf /Library/Audio/Plug-Ins/HAL/LINK4MAC.driver && sudo killall coreaudiod
```
```bash
rm -rf ~/Applications/LINK4MAC.app "$HOME/Library/Application Support/LINK4MAC" /usr/local/bin/link4mac ~/bin/link4mac
```

## License
MIT. See [LICENSE](LICENSE).
