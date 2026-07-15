# VisionFive 2 S7 Zephyr AMP

This branch runs Zephyr on the JH7110 S7 hart while Linux runs on the four
U74 harts. It also contains the shared-memory services used to operate and
debug Zephyr from Linux with a single UART cable.

Pair it with these U-Boot branches:

- `vf2-amp-s7-zephyr-u74-linux` for the AMP SPL that loads S7 Zephyr from
  SD `/boot/zephyr.bin` or UART XMODEM, then starts Linux from QSPI.
- `vf2-linux-amp-reserved` for the full OpenSBI/U-Boot firmware that reserves
  `0x6e400000-0x6fffffff` from Linux.

## Build

From the west workspace root:

```sh
cd /home/linux/zephyrproject
goenv
west build -p always -b visionfive2/jh7110 \
    zephyr/samples/boards/starfive/visionfive2_amp_heartbeat
```

The SPL payload is:

```text
/home/linux/zephyrproject/build/zephyr/zephyr.bin
```

For SD boot, install it as `/boot/zephyr.bin` in the running VisionFive 2
Linux system. For UART fallback, transmit the same raw file with XMODEM when
the AMP SPL asks for it.

## Shared-memory layout

The sample keeps UART0 for Linux and exports these interfaces instead:

| Address | Function |
| --- | --- |
| `0x6e400000` | S7 boot ID and heartbeat |
| `0x6e401000` | 64 KiB Zephyr log ring |
| `0x6e411100` | CRC-protected persistent crash record |
| `0x6e412000` | Bidirectional Zephyr shell rings |

Before using the Linux tools, verify that U-Boot reserved the complete range:

```sh
grep -i 6e400000 /proc/iomem
```

It must report:

```text
6e400000-6fffffff : Reserved
```

## Linux log reader

The standalone v4 reader is:

```text
samples/boards/starfive/visionfive2_amp_heartbeat/tools/vf2-zephyr-log_v4.py
```

Run it as root because it maps reserved physical memory through `/dev/mem`:

```sh
sudo python3 vf2-zephyr-log_v4.py
```

It validates and prints a persistent crash record first, then follows the
live log ring. The crash record includes RISC-V trap CSRs, PC, stack pointer,
return address, caller-saved registers, and a CRC-protected tail of the log.
Invalid historical ring metadata is rejected instead of producing a large
stream of NUL bytes or garbage.

`vf2-zephyr-log.py` contains the same v4 implementation and remains available
for compatibility with the original command name.

## Linux-to-Zephyr shell

The standalone v4 shell client is:

```text
samples/boards/starfive/visionfive2_amp_heartbeat/tools/vf2-zephyr-shell_v4.py
```

Run it from Linux:

```sh
sudo python3 vf2-zephyr-shell_v4.py
```

Press `Ctrl-]` or `Ctrl-\\` to leave the Zephyr session and return to the
Linux terminal. Shell traffic and logging use separate rings, so the log
reader can continue running while the interactive shell is connected.

Useful commands include:

```text
kernel threads
device list
amp status
amp log status
amp log test
amp crash
```

`amp crash` raises an oops in a disposable Zephyr thread to test persistent
crash capture without intentionally stopping the entire S7 system.

## Debugging notes

The persistent record survives the failed Zephyr thread and can be read by
Linux as long as Linux remains alive and the shared DRAM is intact. This is
not a hardware fault-containment boundary: a true S7 kernel panic, a shared
interrupt-controller error, or arbitrary memory corruption can still affect
Linux. Use `amp crash` for routine validation and reserve forced kernel panics
for controlled tests.
