# Perspicua

![platform](https://img.shields.io/badge/platform-Raspberry_Pi_4B-c51a4a?style=flat-square)
![arch](https://img.shields.io/badge/arch-AArch64_(Cortex--A72)-4a5568?style=flat-square)
![language](https://img.shields.io/badge/written_in-C_%26_Assembly-283593?style=flat-square)
![license](https://img.shields.io/badge/license-MIT-2e7d32?style=flat-square)

Perspicua is a 64-bit, multi-core, UNIX-like operating system kernel for the
Raspberry Pi 4B (BCM2711, Cortex-A72), written for AArch64.

It boots at EL1 with the MMU enabled, runs a preemptive round-robin scheduler
across per-core runqueues, mounts a FAT32 root filesystem from the SD card
through a VFS layer, and execs an ELF init process into userspace. Development
happens against QEMU's `raspi4b` machine and on real hardware; changes are validated on real
hardware before release.

<p align="center">
  <img src="docs/img/boot.png" alt="Perspicua booting to a shell" width="760">
  <br>
  <sub>Booting on a Raspberry Pi 4, then <code>kfetch</code></sub>
</p>

## Status

This describes what exists today. For planned work see
[`docs/order.txt`](docs/order.txt).

**Architecture and boot**
- AArch64 (Cortex-A72), 4 cores via SMP
- Flattened-devicetree (FDT) parsing at boot
- Secondary cores released from the spin table
- Each build names its version, taken from the release tags, in the boot
  banner and `/proc/version`

**Memory**
- Physical page allocator (4KB pages) over all RAM below 4 GB
- 39-bit virtual address spaces, kernel high-half plus per-process user map
- Copy-on-write faults
- Slab and heap allocators; ASID pool
- Out of memory, allocations fail with `-ENOMEM` instead of panicking, and a
  copy-on-write fault that cannot get a page kills only that process

**Processes and scheduling**
- Per-core runqueues, round-robin selection; sleep and wait queues
- Per-core kernel timers that fire at their deadline, not the next tick, and
  kernel threads that take an argument, can be pinned, stopped and joined
- A hung-task detector that names a task stuck in an uninterruptible wait, and
  a core that stopped ticking
- Reschedule IPIs: a woken task runs on an idle core at once, not at its next tick
- Preemptible kernel: a task can be switched out anywhere outside a spinlock
- Sleeping locks: mutex, semaphore, completion, and reader-writer semaphore
- `fork`, `exec` (ELF loader), `exit`, `waitpid`
- Per-process address space, file-descriptor table, signal state, and CPU time
- POSIX-style signals, including job-control stops (SIGTSTP/SIGTTIN/SIGTTOU)

**Filesystems**
- VFS core with an ops table per node and path resolution through mounts
- FAT32 (on-disk root, with long names), devfs, procfs, pipes
- One page cache for file data and for the FAT and directory sectors under it;
  every block request is range-checked against its device

**Drivers**
- UART, GIC, GPIO, mailbox, SD card (4-bit bus, multi-block transfers) and
  block layer
- Framebuffer: `fb` -> `graphics` -> `fb_console` (8x8 font)
- BCM2711 hardware watchdog, opted into with `watchdog=on` in `cmdline.txt`; the
  next boot prints why the last one ended
- Devicetree-driven device and probe model

**User/kernel interface**
- Syscalls numbered in [`uapi/syscalls.h`](uapi/syscalls.h) and dispatched from one
  table in `kernel/core/syscall.c`
- `uaccess` helpers copy across the boundary with fault fixup, so a bad user
  pointer returns an error rather than faulting the kernel
- In-tree freestanding libc shared by kernel and userspace, with buffered
  stdio and a full-screen terminal helper (`term.h`)
- Userspace: `init` and the `sh` shell; the usual command-line tools (`ls`,
  `cat`, `cp`, `grep`, `find`, `sort`, `less`, ...); an editor (`edit`);
  `ptop`, `kfetch` and `bench`; `mandel` and `gfx_demo` on the framebuffer;
  the games `tetris`, `snake`, `2048` and `mines`; and the test programs

**Debugging**
- In-kernel debugger (kdb), lockdep, heap redzones and slab free canaries
- Sampled guard-page allocations that fault on an overflow or use after free
- Fault injection, in test builds, that refuses a chosen heap or page allocation
- Generated symbol tables and GDB helper scripts

## Boot sequence

The primary core enters through `kernel/arch/boot.S`, then calls `main()` in
`kernel/init/main.c`. Stages run in order, because each depends on the ones
before it:

| Stage | Brings up |
|---|---|
| 0 | Devicetree — parse the DTB so later stages can discover memory, CPUs, devices |
| 1 | Console — probe core drivers, framebuffer and text console, tty |
| 2 | Memory — reserve regions, pmm, enable MMU, ASID pool, page cache, rebase DTB, kernel heap |
| 3 | Interrupts and scheduling — IRQ-driven drivers, UART IRQs, timer tick, scheduler |
| 4 | SMP and filesystems — wake secondary cores, VFS, processes, devfs, mount FAT32 at `/`, procfs |

The kernel then enables interrupts and creates `/bin/init.elf` as the first user
process; under `CONFIG_TESTS` the kernel suites run before and just after that.
The boot thread then exits; the scheduler runs everything from that point.

Full detail is in [`docs/architecture.txt`](docs/architecture.txt).

## Building

Requires an AArch64 GCC cross-compiler, CMake, [just](https://github.com/casey/just),
mtools and Python 3, plus QEMU (`qemu-system-aarch64`) to run and test, and
clang-format 22.1.8 for `just format`.

The toolchain file, `cmake/aarch64-none-elf.cmake`, uses the first of
`aarch64-none-elf-gcc` (Arm's bare-metal toolchain), `aarch64-elf-gcc` (Homebrew)
and `aarch64-linux-gnu-gcc` (the `gcc-aarch64-linux-gnu` package on Debian and
Ubuntu) that it finds on PATH. To pick one, give its prefix the first time a tree
is configured: `just cmake_args="-DCROSS_COMPILE=aarch64-elf-" build`. `just gdb`
uses that toolchain's gdb, or `gdb-multiarch` where there is none.

```
just build [type]   Build the project (default: RelWithDebInfo)
just run            Compile and run in QEMU
just run-gui        Run in QEMU with GUI (serial vc)
just test           Build the test kernel and run every suite headless
just test-shell     Build the test kernel and drop to its shell in QEMU
just debug          Compile and start in debug mode (waits for GDB)
just gdb            Connect GDB to the QEMU debug instance
just format         Format the sources (just check-format only checks)
just disasm         Show disassembled kernel
just clean          Remove build artifacts
```

Examples:

```sh
just build            # builds RelWithDebInfo (-O2 -g)
just build Debug      # unoptimized, for stepping through in GDB
just build Release    # optimized, no debug info
```

The output image is `pi4-boot/kernel8.img`, which only `just build` writes. A
configuration given in `cmake_args` lasts for that one command; `just config`
(or `just config build-test`) shows what a tree was last built with.

## Testing

In-kernel test suites live in `kernel/tests/` and are compiled in only under
`CONFIG_TESTS`. They cover memory (pmm, mmu, slab, heap and its redzones),
scheduling and locking (the scheduler, spinlocks, sleeping locks, wait queues,
lockdep), processes, signals and the ELF loader, filesystems (VFS, FAT32
including corrupt media, pipes, procfs), the tty, the SD driver, user-memory
access, syscall bounds, and fault injection. The userspace suites (`test_restart`,
`test_tools`, `test_libc`, `test_syscall`, `test_fcntl`, `test_stop_cont`,
`test_sh` and a seeded `stress` run) then run at the shell. `just test` runs
everything headless through `scripts/run_tests.sh` and fails on a failed
assertion, a panic, a timeout, a missed marker, a suite with fewer tests than its
minimum, or a garbled console echo. See [`docs/testing.txt`](docs/testing.txt).

## Source tree

```
kernel/     arch/ core/ mm/ sched/ fs/ driver/ devicetree/ init/ tests/ include/
libc/       freestanding C library (kernel/, user/, src/, arch/, include/)
uapi/       user/kernel ABI: syscall numbers, error codes, struct layouts
user/       crt0.S and userspace applications (apps/, one file or one directory each)
cmake/      toolchain file, config header template, build-version generator
scripts/    symbol-table generation, GDB helpers, test harness
pi4-boot/   firmware, devicetree blob, and the kernel8.img `just build` publishes
docs/       design and process documentation
```

## Documentation

- [`docs/architecture.txt`](docs/architecture.txt) — how the system fits together
- [`docs/testing.txt`](docs/testing.txt) — the test harness
- [`docs/hardware.txt`](docs/hardware.txt) — wiring, SD card, and booting on a real Pi 4B
- [`docs/coding_style_guidelines.txt`](docs/coding_style_guidelines.txt) — house style
- [`docs/branch_workflow.txt`](docs/branch_workflow.txt) — branch workflow
- [`CONTRIBUTING.txt`](CONTRIBUTING.txt) — making a change end to end

## Credits

The people who built Perspicua, and what each of them contributed, are listed
in [`CREDITS.txt`](CREDITS.txt). Hardware testing runs on
[tcpuart](https://github.com/Sc1pex/tcpuart), a UART-over-Wi-Fi bridge.

## License

MIT. See [`LICENSE`](LICENSE).
