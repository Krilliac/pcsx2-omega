# Omega EE GDB remote endpoint

This fork contains a development-only GDB Remote Serial Protocol endpoint for
the Emotion Engine/R5900 in the desktop Qt host. The headless GS dump runner is
not supported and fails closed if the endpoint is requested. It is disabled
unless `OMEGA_GDB_RSP` is present and is exactly `1`. It always binds IPv4
loopback (`127.0.0.1`) and accepts one client at a time. The default port is
`1234`; `OMEGA_GDB_RSP_PORT` can select a different decimal port from 1 through
65535. There is no bind-address override.

The endpoint does not write guest registers or memory. It does control VM
execution and owns the software breakpoints inserted by its client. Supported
RSP operations are:

- `qSupported` and chunked `qXfer:features:read:target.xml`;
- stop reason (`?`), complete register read (`g`), and bounded memory read
  (`m`, at most 0x800 guest bytes);
- continue, single-step, and asynchronous Ctrl-C;
- up to 256 aligned four-byte EE software breakpoints (`Z0`/`z0`);
- detach and connection-loss cleanup.

Register and memory writes (`G`, `P`, `M`, and `X`) are rejected. `Z0`/`z0` is
the only breakpoint type implemented. Every other type is answered with an empty
packet: the hardware breakpoint and watchpoint types assigned today
(`Z1`/`Z2`/`Z3`/`Z4` and their `z` forms) and any type RSP assigns later alike.
An empty packet is the only RSP reply that marks a breakpoint type
unimplemented; an error reply would instead claim the type exists and merely
failed, so GDB would keep requesting it. A `Z0`/`z0` request this endpoint
refuses, and a `Z`/`z` with no type field at all, still answer `E01`. Packets
are bounded to 0x1000 payload bytes. An unescaped `$` resynchronizes the parser
onto a new packet. This first loopback-only version uses normal RSP ACK/NACK
validation but does not retain replies for NACK retransmission.

The RSP `k` packet closes only the debug session: it removes remote-owned
state and leaves the VM paused. It never claims to terminate or shuts down the
PCSX2 VM.

## Safety and lifecycle rules

The socket thread only frames, validates, and queues requests. All VM state,
register, memory, disassembly, and breakpoint work runs on the PCSX2 CPU thread.
The paused Qt event loop continues servicing that queue, so the endpoint does
not add an emulator-style stop loop.

Attaching pauses a running VM coherently. A clean detach or ordinary connection
loss resumes only when the VM was running before attach and breakpoint
exclusivity remained intact. A VM that was already paused remains paused. Reset,
savestate load, and shutdown invalidate the current VM epoch, disconnect the
client, and remove only tagged breakpoints inserted by that client.

The endpoint refuses a session when any EE/IOP breakpoint or memcheck already
exists. It also fails closed if the Qt debugger mutates breakpoint state during
a session. This mutual exclusion is necessary because the underlying PCSX2
breakpoint collection has no general multi-owner transaction model.

Omega front-end and VUM trace producers are mutually exclusive with this
endpoint. If either trace mode is requested or armed, VM startup with
`OMEGA_GDB_RSP=1` fails. Do not combine their environment variables.

Although the listener is loopback-only, register and memory replies can contain
private game data. Do not capture RSP traffic in repository files, CI artifacts,
issues, or pull requests. Disc images, BIOS files, savestates, RAM dumps, and
other proprietary inputs remain outside every worktree.

## Connecting GDB

Start this PCSX2 build with the endpoint explicitly enabled, boot the owned
title, then connect an external GDB:

```gdb
set architecture mips:5900
set endian little
target remote 127.0.0.1:1234
```

The inline `target.xml` declares `mips:5900`; the register-schema contract
encodes scalar packet bytes little-endian. External GDB must set the endian
explicitly when no loaded ELF establishes it before `target remote`.

The standard MIPS register view exposes the low 64 bits of each 128-bit EE GPR,
plus the required CP0 and FPU features. `org.openomega.ps2.ee` preserves EPC,
every GPR/HI/LO upper half, SA, and the scalar FPU accumulator. The complete
`g` packet is 708 bytes (1416 hexadecimal characters) in increasing register
number order.
