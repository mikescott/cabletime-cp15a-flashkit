# Cabletime CP15A Flashkit

The `cp15a` tool manages the firmware of a Cabletime CP15A (CT-CMHF8K-ZG) USB-C to HDMI adapter.

Use of this tool is **entirely at your own risk**.

## Contents

- [4K 120Hz on early Apple Silicon Macs](#4k-120hz-on-early-apple-silicon-macs)
- [Compatibility](#compatibility)
- [Requirements](#requirements)
- [Firmware](#firmware)
- [Build](#build)
- [Flash Your Adapter](#flash-your-adapter)
- [Restore Your Original Firmware](#restore-your-original-firmware)
- [Commands](#commands)
- [Troubleshooting](#troubleshooting)
- [How it works](#how-it-works)
- [Background](#background)
- [Credits](#credits)

## 4K 120Hz on early Apple Silicon Macs

Some early Apple Silicon Macs only have an HDMI 2.0 port, which is limited to 4K 60Hz. On some models, macOS also caps USB-C to HDMI adapters at 4K 60Hz, even though the USB-C port can output 4K 120Hz over DisplayPort. Some third-party adapters can get around this cap with the right firmware, because macOS then treats the connection as DisplayPort instead of HDMI.

The Cabletime CP15A is advertised as being able to output 4K 120Hz on these Macs, but the stock firmware (7.02.110) stops this in two ways:

1. It edits the display’s EDID to hide high-bandwidth modes from macOS; and
2. Separately it reports a bandwidth cap that blocks HDR even once those modes are available. Output was capped at 4K 60Hz.

Using the Cable Matters 7.02.116 firmware I was able to achieve 4K 120Hz with HDR.

## Compatibility

This tool has only been confirmed to work with an M1 Pro Mac + macOS 26.7.1 + CP15A + Firmware 7.02.116 + Samsung S90F TV.

It may work with other adapters using a Synaptics VMM7100 chip. If you have a Cable Matters adapter, use their official tools instead.

The tool uses undocumented, unsupported macOS functions, so a macOS update could stop it working. It was built and tested on macOS 26.7.1 (build 25G241).

## Requirements

- Xcode command line tools: `xcode-select --install` or download the binary from the releases.
- An Ultra High Speed HDMI cable.
- A display connected to the adapter with a picture. The DisplayPort interface this tool uses only works while the adapter is driving a display.

## Firmware

I used the 7.02.116 image (`BC_CM_MBP4k120_7.02.116.fullrom`) from the
[vm7100tool_macos](https://github.com/alexsorokoletov/vm7100tool_macos) repo.

Verify you have the same file:

```
shasum -a 256 BC_CM_MBP4k120_7.02.116.fullrom 
f798235baf263595ae7d47bb8b8e6615c46ea06421d6bea52c08f3280fa31e4c  BC_CM_MBP4k120_7.02.116.fullrom
```

## Build

```
clang cp15a.c -o cp15a -framework IOKit -framework CoreFoundation
```

## Flash Your Adapter

```
./cp15a check                         # confirm it's a supported VMM7100
./cp15a backup original.fullrom       # needed to restore;
./cp15a stage new-firmware.fullrom    # erase scratch, write, verify
./cp15a activate                      # commit to the inactive bank
```

Run `backup` before flashing, while the adapter is still on its original firmware.

Only run `activate` after `stage` says **"verified byte-for-byte."** If it reports a mismatch, nothing was committed. Run `stage` again.

**Do not unplug the adapter** while `activate` is running. It can take over a minute.

If it times out, run `./cp15a banks` to check. It may have finished despite the timeout.

When `activate` succeeds, unplug the adapter and plug it back in. Then confirm the new firmware is in a valid bank:

```
./cp15a banks

bank 0 (physical 00000): version 7.02.110   trailer invalid/blank
bank 1 (physical 50000): version 7.02.116   trailer VALID (bootable)
```

## Restore Your Original Firmware

If you have problems with the new firmware, restore the original from the backup you made:

```
./cp15a stage original.fullrom
./cp15a activate
```

## Commands

| Command | Description |
|---|---|
| `./cp15a check` | Confirms a supported VMM7100 and prints both banks. Read-only. |
| `./cp15a banks` | Each bank's firmware version and whether its trailer is valid. Read-only. |
| `./cp15a backup FILE` | Rebuilds the 1 MB flash into FILE (physical order), ~10 min. Read-only. |
| `./cp15a stage FILE` | Takes a 1 MB `.fullrom` (uses the bank with the valid trailer) or a single bank. Erases scratch, writes the bank there, verifies it. Does not commit it. |
| `./cp15a activate` | Commits the staged image to the inactive bank and switches to it. |

## Troubleshooting

| Problem | Description |
|---|---|
| "No Synaptics adapter found" | This tool only works when an image is being displayed. Replug the adapter. |
| `check` says the board ID is unknown | Different adapter/firmware than this was tested on. Don't flash it. |
| `stage` STAGING MISMATCH | Nothing was committed. Check the cable and that the display stays on, then run `stage` again. |
| `activate` returned 5 or 6 | The image isn't signed for this chip. Use a firmware image meant for your adapter. |
| `activate` returned 7 | The firmware is older than the minimum version the adapter accepts. Use an image with the same version or newer. |
| `activate` timed out | Run `./cp15a banks` to check. It may have finished despite the timeout. |
| macOS offers 4K at >120Hz but selecting it shows no image | The adapter does not support more than 4K 120Hz. macOS lists it because the adapter passes through the display's capabilities. Use 120Hz. This tool cannot change this. |

## How it works

### DisplayPort AUX

The VMM7100 accepts the same remote-control commands over the DisplayPort AUX channel that the USB interface would have used. macOS can read and write those registers through its built-in DisplayPort functions. The tool uses this to send its erase, write, verify and activate commands while the adapter is driving the display.

### Stage and Activate

The adapter has two firmware banks and a scratch area.

`stage` erases the scratch area, writes the new firmware there, and checks every byte. Nothing is committed yet.

`activate` commits it. It re-checks the firmware's signatures, copies it into the bank that is not running, and switches to that bank. The old firmware stays in place, so if `activate` is rejected or interrupted the adapter still boots it.

## Background

It was created because no flasher could be found that worked on macOS.

### Windows Flashers

The Windows-based flashers did not work in Parallels.

### Cable Matters Firmware Update Tool

The Cable Matters Firmware Update Tool for macOS could not detect the adapter.

Its control interface is a USB HID device, but it is missing the inbound endpoint that HID requires. As a result, macOS does not load a driver for it and it does not appear in the list of HID devices the tool searches.

### Direct USB

Using the USB interface directly did not work either. Flash reads returned zeros and writes failed, so USB could not be used to flash. This tool uses DisplayPort instead.

## Credits

* The remote-control protocol comes from fwupd's synaptics-mst plugin.
* The macOS DisplayPort AUX calls come from [auxpane](https://github.com/TinkeringDao/auxpane)
(MIT).
