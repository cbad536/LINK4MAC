# LINK4MAC

Program and audio handler for the LiNK500MP MK2 and macOS. It ensures Bluetooth reconnects after a lost connection, without the need to re-pair in Bluetooth settings.

Use a LiNK500MP MK2 (Lab599 TX-500MP) over Bluetooth only on macOS, for CAT, receive and transmit audio. The Link500 must be in mode 3 (Bluetooth CAT + audio).

> **In development.** The design is in [SPEC.md](SPEC.md); there's nothing to install yet.

## What it does
- **CAT:** a serial port at `~/Library/Application Support/LINK4MAC/cat` that keeps working after Bluetooth drops and reconnects. Point rigctld at it.
- **Audio:** keeps the Link500's hands-free audio up for the whole session.
- **LINK4MACrx / LINK4MACtx:** audio devices that convert the Link500's 16 kHz audio to and from the rate your app uses. JS8Call, for example, uses 48 kHz.
- When the link drops, it pages the Link500 until it's back. It never restarts your apps, and it never keys the radio.

## Requirements
- macOS 14 (developed on macOS 14.6.1, Apple silicon).
- Xcode Command Line Tools. The installer offers to install them.
- The Link500 paired with the Mac.
- An admin password, needed once, for the audio driver.

## Install
```bash
curl -fsSL https://raw.githubusercontent.com/cbad536/LINK4MAC/main/install.sh | bash
```
This downloads the source, builds it, installs it, and starts LINK4MAC. It then starts by itself at every login.
- **Audio interruption:** installing the driver restarts the Mac's audio service, which interrupts audio in all apps for a moment. The installer asks before it does this.
- **First run:** allow Bluetooth and Microphone access for LINK4MAC when macOS asks.

## Commands
```
link4mac install    install and start; start at every login
link4mac start      start LINK4MAC
link4mac stop       stop LINK4MAC and release the Link500
link4mac restart    stop, then start
link4mac status     link, CAT, audio and buffer state
link4mac remove     uninstall everything (asks first)
link4mac help       show this list (also -h, --help)
link4mac probe      test CAT: send FA; and print the reply
link4mac log        follow the log
```

## Set up your apps
Run one audio app at a time.

| App | CAT | Input | Output |
|---|---|---|---|
| rigctld | `rigctld -m 2050 -r "$HOME/Library/Application Support/LINK4MAC/cat" -s 9600 -t 4532` | – | – |
| JS8Call | Hamlib NET rigctl, `127.0.0.1:4532`, PTT CAT | LINK4MACrx, Mono | LINK4MACtx |
| data2g modem | `--rig-model 2 --rig-device 127.0.0.1:4532 --ptt-method cat` | `--input-device LINK4MACrx` | `--output-device LINK4MACtx` |

Only one program should drive PTT through rigctld.

## Troubleshooting
- **Check first:** run `link4mac status`.
- **The link doesn't come back:** after a few minutes, turn Mac Bluetooth off and on. If the Link500 isn't listed after that, remove it in Bluetooth settings and pair it again.
- **CAT doesn't answer:** run `link4mac probe`. If it gets a reply, restart rigctld.
- **No receive audio in your app:** check that the input is LINK4MACrx, and that `status` shows audio coming in. After the link drops and comes back, restart the app.
- **Log:** `~/Library/Application Support/LINK4MAC/link4mac.log`.

## Remove
```bash
link4mac remove
```
It lists everything it will delete and asks before deleting anything. It restarts the Mac's audio service, so audio stops in all apps for a moment. No reboot is needed, and the Link500 pairing is left as it is.

**By hand,** if the `link4mac` command is missing:
```bash
launchctl bootout gui/$(id -u)/io.github.cbad536.link4mac
rm -f ~/Library/LaunchAgents/io.github.cbad536.link4mac.plist
sudo rm -rf /Library/Audio/Plug-Ins/HAL/LINK4MAC.driver
sudo killall coreaudiod
rm -rf ~/Applications/LINK4MAC.app "$HOME/Library/Application Support/LINK4MAC"
rm -f /usr/local/bin/link4mac ~/bin/link4mac
```

## License
MIT. See [LICENSE](LICENSE).
