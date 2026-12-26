# Flashing a Synaptics VMM7100 adapter over DisplayPort — how it works

Technical notes behind `cp15a`: how the VMM7100's remote-control flash protocol
was reverse-engineered, so the tool can be audited and ported. Worked out on a
Cabletime CP15A (MacBook Pro M1 Pro, macOS 26, Samsung S90F); flashing Cable
Matters 7.02.116 onto it enabled 4K 120Hz HDR.

Findings are marked **Measured** (seen from this adapter), **Inferred** (from
code or other firmware versions) or **Reported** (forum/website, unchecked).

## Hardware

| Item | Value |
|---|---|
| Adapter | Cabletime CP15A, SKU CT-CMHF8K-ZG |
| Chip | Synaptics VMM7100, "Spyder" family (measured) |
| Stock firmware | 7.02.110 (`6e` from DPCD `0x50C`) |
| Board ID | `00 20` at `0x9000020E` (measured) — `cp15a check` reads this |
| USB ID | `06cb:7100`, release `02b0` (measured) |

## Why flash

The stock 7.02.110 firmware limits the display in two separate ways.

**It edits the EDID to hide modes from Macs (measured).** The adapter keeps its
own copy of the TV's EDID and, when it detects an Apple source, zeroes the
FRL-rate nibble in the HDMI Forum VSDB (OUI `C4:5D:D8`): the byte reads `0b`
instead of `6b`, and the four 4K 100/120Hz modes disappear. Writing a non-Apple
computer ID (OUI `00 04 4B`) to DPCD `0x300` flips that byte back to `6b` and the
modes return within ~0.3s, so the edit is the adapter's and is gated on Apple
detection. macOS does not strip these modes itself: over the Mac's own HDMI port
the same TV shows `6b` and all four modes. This is the mechanism the old
EDID-override / computer-ID workaround exploited.

**It reports a 600 MHz bandwidth cap that limits HDR (inferred from
disassembly).** The firmware answers DisplayPort DPCD reads from code and
hard-codes the adapter as an HDMI downstream port (`0x0005` = `1d`) with a
600 MHz TMDS cap at DPCD `0x80` (`0b`). Even the maximum `0x81` value (637.5 MHz)
is below the 742.5 MHz needed for 10-bit 4:2:0 at 4K 120Hz, so an HDMI-type port
can never reach HDR at 120Hz. **No RAM write changes it** — the relevant bytes
are constants in 7.02.110's handler (`0x80024cee`), with none of the config-gated
branches that 7.02.116 has (measured: writing RAM `0x90000005`/`0x9000025B`
changed nothing). This is why even feeding macOS the TV's real EDID (via
BetterDisplay) still capped at 4K60: the modes were only half the problem.

Exactly who is to blame for the HDR cap is unclear — the adapter reports 600 MHz
but appears to also advertise 48 Gbps HDMI 2.1 in the same data, which macOS may
ignore. Either way, replacing the firmware is the only way to lift both limits.

7.02.116 is firmware for a near-identical Cable Matters adapter. Its config's
board ID (`00 20`) and EDID (`0x0–0x100`) are identical to the CP15A's, so it
runs correctly on this board.

## Flash transport

Over **DisplayPort AUX**, using the Synaptics MST remote-control (RC) protocol
(as in fwupd's synaptics-mst plugin), reached through private macOS functions
`IODPDeviceReadDPCD` / `IODPDeviceWriteDPCD` on `DCPDPDeviceProxy`. The adapter
only answers while it is driving a display.

The adapter's USB HID interface is malformed on this unit (only an OUT endpoint,
no interrupt IN), so macOS never attaches a driver and the vendor USB tools
(`VMMUpdate`, `vmm7100tool`) can't find it; flash reads over USB return zeros.
That is why everything here goes over AUX instead. (`vmm7100tool flash` is also
unsafe regardless: it treats most RC error replies as success.)

RC registers: cap `0x4B0`, state `0x4B1`, cmd `0x4B2`, result `0x4B3`,
len `0x4B8`, offset `0x4BC`, data `0x4C0`. Enable with cmd `0x01` + data
`"PRIUS"`; disable `0x02`. Result codes: 0 success, 1 invalid, 2 unsupported,
3 failed, 4 disabled, 5 config-sign failed, 6 firmware-sign failed, 7 rollback.

## Flash layout

1 MB SPI flash. Two firmware **banks** at physical `0x00000` and `0x50000`, each
`0x50000` long, plus a **scratch/staging** area `0xA0000–0xFFFFF`. Each bank:

| Offset in bank | Contents |
|---|---|
| `0x0000–0x3FFF` | config + EDID |
| `+0x4000` | version (`07 02 6e` = 110, `07 02 74` = 116), then code |
| `+0x4FC00` | 16-byte code header (word 0 = code length) |
| `+0x4FD00` | code RSA signature (256 bytes) |
| `+0x4FE00` | config RSA signature (256 bytes) |
| `+0x4FFF0` | 16-byte bank trailer; last byte is CRC-8/DVB-S2 of the first 15 |

**Every** RC erase/write/sum/CRC offset has `0xA0000` added by the firmware
(measured in code), so an offset of 0 lands at physical `0xA0000`. A flash-order
offset `f` is physical `(f + 0xA0000) mod 1 MB`; the banks therefore read back at
flash offsets `0x60000` and `0xB0000`.

## Signing

Firmware is signed with **RSA-2048, PKCS#1 v1.5 over SHA-256**. The two public
keys are in the 128 KB boot ROM: `0x1A670` (exponent **37**) verifies the config,
`0x1A770` (exponent **65537**) verifies the code.

- Config signature covers `0x0000–0x3FFF`, checked against `+0x4FE00`.
- Code signature covers `0x4000 .. 0x4000+len` (len = header word at `+0x4FC00`),
  checked against `+0x4FD00`. It does **not** bind the config, header or trailer.
- The trailer is a plain CRC-8/DVB-S2 record, not a signature; the boot ROM reads
  it to decide a bank is bootable.

All four stock images (102, 110, 116, 123) verify under these keys. A modified
config or code cannot be re-signed without the private keys, so only
vendor-signed images will pass `activate`.

## RC commands used (7.02.110 handlers, from the backup's code)

Dispatcher at `0x80029D46`; only `0x01` works until RC is enabled.

- **Sum `0x11` / CRC-16 `0x17`** — return a 4-byte byte-sum / CRC-16/UMTS of a
  flash range. Read-only; used to verify staging and, two bytes per CRC
  (one-to-one with init 0), to read flash back (reads via `0x30` return zeros).
- **Erase `0x14`** (`0x80029C36`) — argument in the data field; `0xFFFF` erases
  64 KB blocks `0x0A–0x0E` (`0xA0000–0xEFFFF`), i.e. scratch only. Also clears
  the raw-write flags.
- **Write `0x20`** (`0x800288DE`) — ≤ 32 bytes, offset+len ≤ `0x60000`, plus
  `0xA0000`: scratch only.
- **Activate `0x18`** (`0x80029A7A`) — target = the bank not running
  (`0x2020022C` bit 30). Verifies the staged config signature (error 5), code
  signature (error 6) and rollback (error 7), then erases and copies scratch into
  the target bank, re-checks and retries once (error 3 on failure, which also
  invalidates the target). On success it also invalidates the old bank's trailer
  to force the switch. Signature checks can be skipped only if `0x90000027`
  bit 0 is set (it is `48`: not set).
- **Rollback** — enforced (`0x90000027` bit 3): compares bank `+0x4003` against a
  fuse counter; a higher value burns a fuse. `00` in both 110 and 116, so neither
  direction trips it.

7.02.116's RC/erase/write/activate handlers are byte-identical to 110's, so the
same tool flashes in either direction (confirmed by disassembly), which is what
makes rollback possible once on 116.

## The flash sequence (`cp15a stage` + `activate`)

1. Enable RC. Erase scratch (`0x14` with `0xFFFF`).
2. Write the `0x50000` bank image to offsets `0..0x50000` (→ scratch) in 32-byte
   chunks.
3. Verify scratch with the sum and CRC commands against the file, per 64 KB.
   Nothing is committed yet — scratch is not a bank.
4. `activate` (`0x18`): firmware re-verifies both signatures in scratch, copies
   to the inactive bank, and switches to it.

`activate` can take over a minute (hash + verify two signatures, erase a bank,
copy 320 KB). A host-side poll timeout does not mean it failed — `cp15a banks`
shows the real state.

Confirmed result on the CP15A: before, both banks were 110; after `stage 116` +
`activate`, `banks` showed bank 1 = 116 (valid) and bank 0 = 110 (code intact,
trailer invalidated). Replugging booted 116; 4K 120Hz HDR appeared.

## Backup method (`cp15a backup`)

Flash reads (`0x30`) return zeros, but the sum (`0x11`) and CRC (`0x17`) commands
work. A 4 KB block summing to 0 is all zeros; otherwise each 2-byte pair is
recovered from its CRC (one-to-one with init 0), and every block is re-checked
against the adapter's own sum and CRC. The result is saved in physical order. On
stock firmware the two banks are identical, so the second is copied, not re-read.

## References

- [auxpane](https://github.com/TinkeringDao/auxpane): DisplayPort AUX on macOS (MIT)
- [fwupd synaptics-mst](https://github.com/fwupd/fwupd/tree/main/plugins/synaptics-mst): RC protocol and register map
- [vmm7100tool](https://github.com/alexsorokoletov/vm7100tool_macos): USB protocol notes
- [MacRumors: 4K 120Hz over USB-C on Apple Silicon](https://forums.macrumors.com/threads/dp-usb-c-thunderbolt-to-hdmi-2-1-4k-120hz-rgb4-4-4-10b-hdr-with-apple-silicon-m1-m5-now-possible.2381664/)
