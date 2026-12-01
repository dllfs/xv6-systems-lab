# xv6 Systems Lab

Luojia Ding's CSC3150 operating-systems coursework, built on MIT's xv6 RISC-V teaching kernel. The xv6 kernel and its existing utilities are upstream work; the project additions concern scheduling, debugging, and file-backed memory mappings. The upstream MIT license is retained.

## Repository layout

- `scheduler/`: a source snapshot of the xv6 scheduler project, including its kernel, user programs, Makefile, and GDB/Python visualization tools.
- `mmap/old/`, `mmap/new/`, `mmap/source/`: the separate memory-mapping assignment's saved kernel-file variants. These are reviewable source fragments, not a standalone build or patches verified against the scheduler snapshot.

## Multilevel feedback queue scheduler

The scheduler uses three queues with time slices of 3, 6, and 12 ticks. The implementation connects process selection, timer-driven demotion, round-robin cursors, and periodic priority boosts. Read `scheduler/kernel/proc.c`, `scheduler/kernel/proc.h`, and `scheduler/kernel/trap.c`. `scheduler/user/Q3_test.c` supplies CPU-bound and sleeping workloads.

For a single-CPU inspection run, install a RISC-V GCC toolchain, GNU Make, QEMU's RISC-V system emulator, Perl, and bc, then run:

```sh
cd scheduler
make CPUS=1 qemu
```

At the xv6 shell, run `Q3_test`. The Makefile checks its required QEMU version. The original upstream build notes are in `scheduler/README`.

## Memory-mapping assignment

The saved files cover VMA bookkeeping, lazy file-backed page faults, mapping permissions, and mapping handling around fork, unmap, and exit. The three folders preserve the local assignment variants rather than silently merging them with a different xv6 version.

## Validation and limitations

This is an educational source snapshot, not a production kernel. It has not been rebuilt or booted as part of this publication. Timing depends on logging and workload configuration. The scheduler includes experimental debugging controls and shared scheduling state; no multicore correctness guarantee is claimed. The mmap fragments need their matching assignment scaffold and further lifecycle/error-path validation.

Original xv6: https://github.com/mit-pdos/xv6-riscv
