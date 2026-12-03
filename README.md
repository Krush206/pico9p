# pico9p

A lightweight 9P file server for the Raspberry Pi Pico RP2040, built on the
[c9](https://github.com/c9s/c9) 9P library. It serves a small flash-backed 9P
tree over USB CDC (no UART available on this target).

## Layout

```
src/
  main.c          # entry point: LED, srv_init, TinyUSB init, c9 context, s9proc loop
  9psrv.c         # 9P server logic (node pool, fid table, GPIO, flash store, dispatch)
  usb.c           # TinyUSB CDC-only device descriptors
  fat32.c         # FAT32 filesystem over the reserved flash region
  include/
    c9/proto.h    # 9P (de)serialization, ctx/server response helpers
    c9/fs.h       # POSIX-like blocking file API
    c9/fs9p.h     # 9P client file API
    fat32.h       # FAT32 public API (create/read/write/remove/list/format)
    9psrv.h       # Srv/SrvNode/SrvFid structs, QID constants, srv_init/srv_t declarations
    tusb_config.h # TinyUSB configuration (CDC-only, RP2040)
  lib/
    c9/
      proto.c     # c9 protocol (de)serialization
      fs9p.c      # c9 POSIX-like file API
CMakeLists.txt    # build: c9 library + pico9p executable
```

## Served 9P tree

```
/
/dev/              directory
/dev/gpio0..gpio29  read => "0"/"1", write "0"/"1" to drive the pin
/flash/            directory
/flash/data/       directory holding FAT32 file data files
/flash/data/<name> file stored in the FAT32 volume (create/read/write/remove)
/flash/ctl         control file: write "format" to reformat; read reports usage
/flash/<name>      files stored directly under /flash (create/remove prohibited
                    outside /flash/data)
```

### QID constants

| Constant | Value | Meaning |
|---|---|---|
| `SRV_QID_ROOT` | 0 | `/` directory |
| `SRV_QID_DEV` | 1 | `/dev/` directory |
| `SRV_QID_FLASH` | 2 | `/flash/` directory |
| `SRV_QID_GPIO_BASE` | 10 | `gpioN` => `10 + N` |
| `SRV_QID_DATA` | 100 | `/flash/data/` directory |
| `SRV_QID_CTL` | 101 | `/flash/ctl` file |
| `SRV_QID_FLASH_BASE` | 200 | flash files => `200 + index` |

## Transport

USB CDC only (TinyUSB device stack, bare metal, no RTOS). SDK stdio over USB and
UART is disabled so the CDC interface is owned entirely by the 9P server.

Device: VID 0xCafe, PID 0xC001, single CDC interface.

### USB resilience

`flash_range_erase()` disables interrupts ~100ms per 4KiB sector and
`flash_range_program()` ~1ms per sector, which can starve the TinyUSB ISR and
cause the host to disconnect during format/create/write operations. The firmware
mitigates this with:

- `fat32_flash_sync()` — pumps `tud_task()` before and after every flash erase
  and program call so pending USB transfers complete before interrupts are
  disabled and missed events are caught up afterwards.
- `fat32_usb_recover()` — pumps `tud_task()` 200 times after format and FAT
  flush sequences to let the USB stack recover from cumulative interrupt
  starvation.
- `cdc_read()` / `cdc_end()` (in `main.c`) — check `tud_connected()` /
  `tud_cdc_connected()` inside their loops and abort on disconnect instead of
  blocking forever.
- Main loop — when `s9proc()` returns an error (e.g. host disconnected during a
  flash operation), immediately re-initializes TinyUSB so the device
  re-enumerates and the host can reconnect.

## Flash storage geometry

- Volume: last 256 KiB of flash (offset `0x00180000`, size `0x00040000`),
  overridable with `-DPICO_9P_FLASH_OFFSET=... -DPICO_9P_FLASH_SIZE=...`.
- 512-byte sectors, 4KiB clusters (one RP2040 flash sector per cluster).
- FAT32, FAT cached in SRAM (64 entries x 4 bytes = 256 B).
- Clusters 2..64 (63 max clusters, `FAT32_MAX_CLUSTERS=63`).
- 8.3 short filenames only (no LFN). Names are canonicalized to uppercase
  8.3 immediately on create, so a file created as `test.txt` appears as
  `TEST.TXT` without requiring a reboot.
- Reads served via XIP; writes erase + program the containing flash sector.

## Build

Requires the Raspberry Pi Pico SDK and `arm-none-eabi-gcc`:

```sh
mkdir build
cd build
cmake -DPICO_SDK_PATH=/path/to/pico-sdk-2.3.1 \
      -DPICO_TOOLCHAIN_PATH=/path/to/gcc-arm-none-eabi-10.3-2021.10 \
      ..
make
```

Outputs: `build/pico9p.elf`, `build/pico9p.uf2`, `build/libc9.a`.

Compile flags: `-Wall -ansi -pedantic` (zero warnings expected).

Flash via picotool:

```sh
/opt/picotool-2.3.1/build/picotool load build/pico9p.uf2
/opt/picotool-2.3.1/build/picotool reboot
```

## c9 library

The bundled c9 library (in `src/lib/c9/` with headers in `src/include/c9/`) is
a freestanding C 9P implementation: zero dependencies, no dynamic memory, only
`<stdint.h>`/`<string.h>`. It provides:

- `proto.[ch]` — 9P message (de)serialization and tag allocation
- `fs.h` / `fs9p.[ch]` — POSIX-like blocking file API over a 9P context

The library is built with both client and server interfaces enabled
(`fs9p.c` needs the client functions).

## Connection (host side)

Requires [plan9port](https://9fans.github.io/plan9port/). Export `PLAN9` and
add its bin directory to `PATH`:

```sh
export PLAN9=/opt/plan9port-master
export PATH="$PLAN9/bin:$PATH"
```

Attach the Pico over USB CDC, then bridge it to a Unix socket with socat:

```sh
rm -f /tmp/pico9p.sock
socat unix-l:/tmp/pico9p.sock,unlink-early open:/dev/ttyACM0,raw,echo=0,b115200 &
```

Mount the 9P tree:

```sh
mkdir -p /tmp/ns.root
9 srv 'unix!/tmp/pico9p.sock' &
```

Operate on the tree using the socket name (no `-a` argument needed):

```sh
9 9p ls unix!/tmp/ns.root.:0/unix
9 9p read /flash/ctl unix!/tmp/ns.root.:0/unix
```

Or pass the address explicitly with `-a`:

```sh
9 9p -a 'unix!/tmp/ns.root.:0/unix' ls /
```

## ctl file (`/flash/ctl`)

- `read /flash/ctl` → reports volume usage, e.g. `formatted=1 used=1/62\n`
- `write "format" to /flash/ctl` → reformats the FAT32 volume and re-enumerates
  the flash file tree so it matches the empty volume
- `write "usage" to /flash/ctl` → no-op (usage is reported via read)

## File operations

- `create /flash/data/<name>` — creates a file. Name must be a valid 8.3 name
  (max 8 characters + up to 3-character extension). The name is stored
  uppercase immediately (e.g. `mixedcase.Txt` is rejected — 9-char name base
  exceeds the 8-char limit; `myfile.TXT` becomes `MYFILE.TXT`).
- `read /flash/data/<name>` — returns file contents.
- `write /flash/data/<name>` — writes to the file at the current offset.
- `remove /flash/data/<name>` — deletes the file.
- Any create/remove outside `/flash/data/` (including directly under
  `/flash/`) returns an error.

## GPIO

- `/dev/gpio0` through `/dev/gpio29`: read returns `"0"` or `"1"`; writing
  `"0"` or `"1"` drives the pin.
- GPIO25 is the onboard LED and indicates flash activity during reads/writes.

## Verification

1. Build: `make -C build` — zero warnings under `-Wall -ansi -pedantic`
2. Flash: `picotool load build/pico9p.uf2` + `picotool reboot`
3. Connect: `export PLAN9`, socat + `9 srv` + `9 9p`
4. `read /flash/ctl` → `formatted=1 used=1/62`
5. `create /flash/data/test.txt` → `ls /flash/data/` → `TEST.TXT` (uppercase,
   immediately, no reboot required)
6. Write/read round-trip on `/flash/data/TEST.TXT`
7. `write "format" to /flash/ctl` → USB stays connected, `read /flash/ctl`
   still works
8. Create/remove outside `/flash/data/` → error
