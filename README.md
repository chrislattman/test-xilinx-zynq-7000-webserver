# Arty Z7-20 web server with FreeRTOS + lwIP

This is essentially a bare metal version of https://github.com/chrislattman/webserver/blob/master/server.c

It serves a firmware update page using lwIP's built-in HTTP server. Uploading a `BOOT.BIN` writes it to the inactive
slot in QSPI flash and reboots into it. If the new firmware doesn't come up, the board rolls back to the previous one.

## Network setup

At boot the board requests an address over DHCP. If that times out, it falls back to the static address `192.168.1.10/24` (LED0 blinks once). Either way, the server listens on port 8080.

### Through a router/gateway

Plug the board into your router. It gets an address over DHCP and prints it on the UART (115200 8N1). Browse to `http://<board-ip>:8080/`.

### Direct Ethernet cable to a Linux PC

With nothing to answer DHCP, the board uses `192.168.1.10`. Give the PC's wired interface a static address on the same subnet. Leave out the gateway so your other connection (e.g. Wi-Fi) stays the default route:

```
nmcli con mod "Wired connection 1" ipv4.method manual ipv4.addresses 192.168.1.2/24 ipv4.gateway "" ipv4.never-default yes
nmcli con up "Wired connection 1"
```

Replace `Wired connection 1` with your wired profile's name (`nmcli con show`). Then reset the board, wait for the DHCP timeout, and browse to `http://192.168.1.10:8080/`.

The addresses on the direct link:

| Address | What it is |
| --- | --- |
| `192.168.1.10` | The board. This is the fallback address set in `set_static_ip()` in `sw/freertos_lwip_web_server/src/network.c` (also the default in Xilinx's lwIP examples). |
| `192.168.1.2` | The PC's wired interface. Any free address in `192.168.1.2`-`192.168.1.254` other than `.10` works. |
| `192.168.1.1` | The board's default gateway, also set in `set_static_ip()`. No device has this address on a direct link. That's fine: the PC is on the same `/24` subnet, so the board reaches it directly and never uses the gateway. |

The `/24` mask (`255.255.255.0`) puts every `192.168.1.x` address on one network, so they reach each other without a router. The PC needs no gateway on this link either, which keeps its default route on its other connection.

To switch the profile back to DHCP:

```
nmcli con mod "Wired connection 1" ipv4.method auto ipv4.addresses "" ipv4.never-default no
nmcli con up "Wired connection 1"
```

## Firmware updates

### QSPI flash layout

| Offset | Size | Contents |
| --- | --- | --- |
| `0x000000` | 1 MB | A/B selector (`selector.bin`: only the FSBL) |
| `0x100000` | 256 KB | Boot record, primary copy |
| `0x140000` | 256 KB | Boot record, backup copy |
| `0x200000` | 6.5 MB | Slot A (a full `BOOT.BIN`: FSBL, bitstream, app) |
| `0x880000` | 6.5 MB | Slot B |
| `0xF00000` | 1 MB | Unused |

The layout is defined in `sw/ota_boot/boot_record.h`.

### How it works

- At power-on the BootROM runs the FSBL at offset 0. With the multiboot register at 0, the FSBL acts as the
  selector (`OtaSelectorRun()` in `sw/platform/zynq_fsbl/ota_select.c`). It reads the boot record, picks a slot,
  sets the multiboot register to that slot's offset, and resets. The BootROM then boots the slot's `BOOT.BIN`,
  whose FSBL (the same build) loads the bitstream and the app as usual.
- The page posts the file to `/upload` as `multipart/form-data`. The app holds the whole upload in DDR, checks the
  boot header and partition header checksums, and then writes it to the other slot. All sectors are erased first,
  and the first sector (the boot header) is written last. Finally the boot record is updated to request the new
  slot. The write takes a while (tens of seconds for a 4 MB image).
- The board resets through the selector, which boots the new slot on trial (the slot is not yet marked bootable).

### Rollback

- The app clears the multiboot register as soon as it starts, so any later reset goes back through the selector.
- On a trial boot, `ota_boot_init()` arms the system watchdog (SWDT, 8 s), and a low-priority task feeds it for at
  most 180 s (`OTA_TRIAL_DEADLINE_MS` in `ota.c`). This must stay longer than the 120 s DHCP timeout in `server.c`.
- Once the network is up and httpd is listening, `main_task` calls `ota_confirm()`. That marks the slot bootable in
  the boot record and stops the watchdog.
- If that never happens, the watchdog resets the board. The selector sees that the slot it booted last is not
  bootable, and boots the other slot. A power cut during the trial has the same result.
- If the FSBL fails to load a slot (`FsblFallback()`), `OtaSlotFailed()` marks that slot not bootable and resets
  into the selector.
- `last_update` in `http://<board-ip>:8080/status.json` shows `applied` or `rolled back`.

### Source files

| File | Contents |
| --- | --- |
| `sw/freertos_lwip_web_server/src/server.c` | `main()`, the LEDs, and the web page: SSI handler, multipart parsing, httpd POST callbacks |
| `sw/freertos_lwip_web_server/src/ota.h` | The update API used by `server.c` |
| `sw/freertos_lwip_web_server/src/ota.c` | Boot state, SWDT, `BOOT.BIN` checks, slot writes, and the trial/confirm flow |
| `sw/freertos_lwip_web_server/src/network.c` | Ethernet, PHY, and DHCP bring-up |
| `sw/freertos_lwip_web_server/src/html/` | The pages, compiled in by `makefsdata.py` at build time |
| `sw/ota_boot/` | Boot record and QSPI flash driver, compiled into both the FSBL and the app |
| `sw/platform/zynq_fsbl/ota_select.c` | Slot selection and failure handling in the FSBL (hooked into `main.c`) |
| `sw/boot/` | BIF files and `make_boot.sh` for the boot images |

The FSBL is built from `sw/platform/zynq_fsbl`. If Vitis regenerates the platform, check that the changes to
`main.c`, `CMakeLists.txt` and `UserConfig.cmake` in that directory are still there.

### One-time setup

1. Build the FSBL and the app in Vitis 2025.2.
2. Build the boot images. Run this from a shell where `<Vitis>/settings64.sh` has been sourced:

   ```
   sw/boot/make_boot.sh
   ```

3. Program both images over JTAG. The selector goes at offset 0 and the first app image into slot A:

   ```
   program_flash -f sw/boot/build/selector.bin -offset 0x0 -flash_type qspi-x4-single \
       -fsbl sw/platform/zynq_fsbl/build/fsbl.elf -verify
   program_flash -f sw/boot/build/BOOT.BIN -offset 0x200000 -flash_type qspi-x4-single \
       -fsbl sw/platform/zynq_fsbl/build/fsbl.elf -verify
   ```

4. Set the boot mode jumper (JP4) to QSPI, and power-cycle the board. On the first boot the selector creates the
   boot record and boots slot A.

After this, updates go through the web page: rebuild the app (or the bitstream), run `make_boot.sh` again, and
upload `sw/boot/build/BOOT.BIN`. To upload with `curl` instead (same as submitting the form):

```
curl -F file=@sw/boot/build/BOOT.BIN http://<board-ip>:8080/upload
curl http://<board-ip>:8080/status.json    # after the reboot: check last_update
```

The same file works in either slot, so you don't need a new one just because the
other slot is the target. Uploading the image you just programmed into slot A is a good first test: it goes into
slot B and boots the same firmware from there.

Things that have not been tested on hardware yet:

- The `program_flash` flash type `qspi-x4-single`, which assumes the Arty Z7-20's 16 MB Spansion S25FL128S.
- The QSPI erase and program timings.
- The SWDT reset, and the multiboot soft reset.

Booting over JTAG or from SD works, but uploads are disabled because there are no slots.
