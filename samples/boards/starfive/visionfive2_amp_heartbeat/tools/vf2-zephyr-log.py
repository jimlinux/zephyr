#!/usr/bin/env python3
"""Stream Zephyr logs from the VisionFive 2 AMP shared-memory ring."""

import mmap
import os
import struct
import sys
import time


SHMEM_LOG_ADDR = 0x6E401000
SHMEM_LOG_MAGIC = 0x474F4C5A
SHMEM_LOG_VERSION = 1
HEADER_SIZE = 64
MAX_DATA_SIZE = 64 * 1024
MAP_SIZE = HEADER_SIZE + MAX_DATA_SIZE
HEADER = struct.Struct("<6I2Q")
SHMEM_CRASH_ADDR = 0x6E411100
SHMEM_CRASH_PAGE_ADDR = 0x6E411000
SHMEM_CRASH_OFFSET = SHMEM_CRASH_ADDR - SHMEM_CRASH_PAGE_ADDR
SHMEM_CRASH_MAGIC = 0x48535243
SHMEM_CRASH_VERSION = 2
CRASH_HEADER_SIZE = 256
CRASH_LOG_SIZE = 3584
CRASH_SIZE = CRASH_HEADER_SIZE + CRASH_LOG_SIZE
CRASH_HEADER = struct.Struct("<8I7Q8Q7Q48s")
MASK64 = (1 << 64) - 1


def read_header(memory):
    first = HEADER.unpack_from(memory, 0)
    second = HEADER.unpack_from(memory, 0)
    if first[6] != second[6]:
        return None

    magic, version, header_size, data_size, boot_id, hart_id, write_seq, inverse = second
    if inverse != ((~write_seq) & MASK64):
        return None
    if (
        magic != SHMEM_LOG_MAGIC
        or version != SHMEM_LOG_VERSION
        or header_size != HEADER_SIZE
        or not 0 < data_size <= MAX_DATA_SIZE
    ):
        return None

    return data_size, boot_id, hart_id, write_seq


def crc32(data, crc=0xFFFFFFFF):
    for value in data:
        crc ^= value
        for _ in range(8):
            crc = (crc >> 1) ^ (0xEDB88320 if crc & 1 else 0)
    return (~crc) & 0xFFFFFFFF


def read_crash(memory):
    start = SHMEM_CRASH_OFFSET
    end = start + CRASH_SIZE
    first = bytes(memory[start:end])
    second = bytes(memory[start:end])
    if first != second:
        return None

    values = CRASH_HEADER.unpack_from(second)
    magic, version, size, stored_crc = values[:4]
    if (magic != SHMEM_CRASH_MAGIC or version != SHMEM_CRASH_VERSION or
            size != CRASH_SIZE):
        return None
    if stored_crc != crc32(second[4:12] + second[16:]):
        return None
    log_tail_size = values[7]
    if log_tail_size > CRASH_LOG_SIZE:
        return None
    return values, second[CRASH_HEADER_SIZE:CRASH_HEADER_SIZE + log_tail_size]


def write_safe(data):
    output = []
    for value in data:
        if value in (9, 10, 13) or 32 <= value <= 126:
            output.append(chr(value))
        else:
            output.append(f"\\x{value:02x}")
    sys.stdout.write("".join(output))
    sys.stdout.flush()


def print_crash(memory):
    result = read_crash(memory)
    if result is None:
        return None

    crash, log_tail = result
    (_, _, _, crc, boot_id, reason, hart_id, _, log_seq, mcause, mtval,
     mepc, mstatus, ra, sp, *registers) = crash
    a = registers[:8]
    t = registers[8:15]
    print("[vf2-zephyr-log] persistent crash record", file=sys.stderr)
    print(f"  boot={boot_id} hart={hart_id} reason={reason} "
          f"log_seq={log_seq} crc=0x{crc:08x}", file=sys.stderr)
    print(f"  mcause=0x{mcause:016x} mtval=0x{mtval:016x}", file=sys.stderr)
    print(f"  mepc=0x{mepc:016x} mstatus=0x{mstatus:016x} "
          f"ra=0x{ra:016x} sp=0x{sp:016x}", file=sys.stderr)
    print("  " + " ".join(f"a{i}=0x{value:016x}"
                          for i, value in enumerate(a)), file=sys.stderr)
    print("  " + " ".join(f"t{i}=0x{value:016x}"
                          for i, value in enumerate(t)),
          file=sys.stderr, flush=True)
    if log_tail:
        print("[vf2-zephyr-log] crash log tail", file=sys.stderr, flush=True)
        write_safe(log_tail)
        if not log_tail.endswith(b"\n"):
            print()
    return boot_id, log_seq


def main():
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    try:
        memory = mmap.mmap(
            fd,
            MAP_SIZE,
            flags=mmap.MAP_SHARED,
            prot=mmap.PROT_READ,
            offset=SHMEM_LOG_ADDR,
        )
        crash_memory = mmap.mmap(
            fd,
            SHMEM_CRASH_OFFSET + CRASH_SIZE,
            flags=mmap.MAP_SHARED,
            prot=mmap.PROT_READ,
            offset=SHMEM_CRASH_PAGE_ADDR,
        )
    finally:
        os.close(fd)

    crash_info = print_crash(crash_memory)

    boot_id = None
    read_seq = 0

    try:
        while True:
            header = read_header(memory)
            if header is None:
                time.sleep(0.1)
                continue

            data_size, current_boot_id, hart_id, write_seq = header
            if boot_id != current_boot_id:
                boot_id = current_boot_id
                if crash_info is not None and crash_info[0] == boot_id:
                    read_seq = write_seq
                else:
                    # Historical ring contents are not independently
                    # validated and can include unwritten shared memory.
                    # Only the crash snapshot is safe to replay.
                    read_seq = write_seq
                print(
                    f"[vf2-zephyr-log] boot={boot_id} hart={hart_id}",
                    file=sys.stderr,
                    flush=True,
                )

            available = write_seq - read_seq
            if available > data_size:
                lost = available - data_size
                print(
                    f"\n[vf2-zephyr-log] lost {lost} bytes",
                    file=sys.stderr,
                    flush=True,
                )
                read_seq = write_seq - data_size

            while read_seq < write_seq:
                offset = read_seq % data_size
                length = min(write_seq - read_seq, data_size - offset)
                chunk = memory[HEADER_SIZE + offset : HEADER_SIZE + offset + length]
                write_safe(chunk)
                read_seq += length

            time.sleep(0.02)
    except KeyboardInterrupt:
        return 0
    finally:
        crash_memory.close()
        memory.close()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except PermissionError:
        print("permission denied: run this program as root", file=sys.stderr)
        raise SystemExit(1)
    except OSError as error:
        print(f"vf2-zephyr-log: {error}", file=sys.stderr)
        raise SystemExit(1)
