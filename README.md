# smol-socket-reproduction

Minimal reproducer for a **NULL pointer dereference in `tsi_stream_setsockopt`**
found in the smolvm guest kernel (6.12.62, arm64).

## The Bug

`tsi_stream_setsockopt` is a socket hook added by smolvm's guest kernel patch
set. It is **not in mainline Linux**.

When any TCP socket calls `setsockopt()` with `SO_RCVTIMEO` (and likely other
`SOL_SOCKET` options), `tsi_stream_setsockopt` passes a **NULL `sock*`**
pointer to the generic `sock_setsockopt()` helper. The helper immediately
dereferences it at offset `+0x18`, crashing the guest kernel and taking the
whole VM down.

### Observed crash (guest kernel 6.12.62, arm64)

```
Unable to handle kernel NULL pointer dereference at virtual address 0x0000000000000018
Mem abort info:
  ESR = 0x0000000096000006
  EC = 0x25: DABT (current EL), IL = 32 bits
  SET = 0, FnV = 0
  EA = 0, S1PTW = 0
  FSC = 0x06: level 2 translation fault
Data abort info:
  ISV = 0, ISS = 0x00000006, ISS2 = 0x00000000
  CM = 0, WnR = 0, TnD = 0, TagAccess = 0
  GCS = 0, Overlay = 0, DirtyBit = 0, Dirty2 = 0
[...]
CPU: 0 UID: 999 PID: 330 Comm: TCPHandler Not tainted 6.12.62 #1
[...]
pc : sock_setsockopt+0xc/0x20
lr : tsi_stream_setsockopt+0x138/0x160
sp : ffff800086e5bb20
x29: ffff800086e5bb20 x28: 0000000000000000 x27: 0000000000000014
x26: ffff800086e5bc50 x25: ffff0000ced7ec00 x24: 0000000000000000
x23: ffff0000c6a3e390 x22: 0000000000000004 x21: 0000000000000001
x20: 0000000000000001 x19: ffff0000c6a3e380 x18: 0000000000000000
x17: 0000000000000000 x16: 0000000000000000 x15: 0000000000000000
x14: 0000000000000000 x13: 0000000000000000 x12: 0000000000000000
x11: 0000000000000000 x10: 0000000000000000  x9: 0000000000000000
 x8: 0000000000000000  x7: 0000000000000000  x6: 0000000000000000
 x5: 0000000000000004  x4: ffff800086e5bc50  x3: 0000000000000004
 x2: 0000000000000014  x1: 0000000000000001  x0: 0000000000000000
[...]
Call trace:
 sock_setsockopt+0xc/0x20
 tsi_stream_setsockopt+0x138/0x160
 __sys_setsockopt+0x138/0x1e8
 __arm64_sys_setsockopt+0x28/0x38
 invoke_syscall+0x50/0x120
 el0_svc_common.constprop.0+0x48/0xf8
 do_el0_svc+0x24/0x38
 el0_svc+0x34/0xd8
 el0t_64_sync_handler+0xc0/0xc8
 el0t_64_sync+0x1a8/0x1b0
```

**Key registers at crash:**

| Register | Value | Meaning |
|----------|-------|---------|
| `x0` | `0x0` | `sock*` argument passed to `sock_setsockopt` — **NULL** |
| `x1` | `0x1` | `level` = `SOL_SOCKET` |
| `x2` | `0x14` | `optname` = 20 = `SO_RCVTIMEO` on arm64 |

### Root cause (hypothesis)

`tsi_stream_setsockopt` intercepts `setsockopt` for certain TCP stream file
descriptors. For at least `SO_RCVTIMEO` it extracts the `sock*` from the
smolvm-specific TSI data structures, but that pointer is NULL (likely because
the socket was not yet associated with a TSI stream, or the TSI state machine
was in an unexpected state). It then calls `sock_setsockopt(NULL, ...)` without
checking, which immediately faults.

The bug is triggered by ClickHouse's `TCPHandler` thread calling
`setsockopt(SO_RCVTIMEO)` on a newly `accept()`ed connection.

---

## Files

| File | Purpose |
|------|---------|
| `repro.c` | Self-contained C reproducer — compile and run inside a smolvm VM |
| `Makefile` | `make repro` builds the binary |
| `run-repro.sh` | End-to-end harness: creates VM, builds, runs, reports verdict |

---

## Quick start

```bash
# One-shot: create VM, build, run, report
./run-repro.sh

# Or step by step inside an existing smolvm VM:
make repro
./repro          # all tests (basic + accept)
./repro basic    # only unconnected-socket setsockopt tests
./repro accept   # only listen/accept/server-side tests
```

### Expected output when bug is **present**

The `./repro` binary will never exit. The VM becomes unreachable.
The harness reports:

```
[run-repro] ❌  VERDICT: BUG PRESENT — VM became unreachable (kernel panic took the VM down)
```

The serial log (`$(smolvm machine data-dir <name>)/agent-console.log`) will
contain the kernel oops trace shown above.

### Expected output when bug is **fixed**

```
[repro] mode=all
[repro] === basic: unconnected TCP socket ===
[repro] created TCP socket fd=3
[repro]   → setsockopt(SOL_SOCKET, SO_REUSEADDR) on unconnected fd=3
[repro]      ok
...
[repro] accept: all setsockopt calls returned to userspace
[repro] DONE — all tests completed without kernel panic
[repro] VERDICT: bug appears FIXED (or never triggered on this build)
```

The harness reports:

```
[run-repro] ✅  VERDICT: BUG FIXED — all setsockopt calls returned to userspace
```

---

## How the reproducer works

`repro.c` exercises two paths:

1. **`run_basic`** — calls `setsockopt()` on a plain unconnected TCP socket,
   cycling through `SO_REUSEADDR`, `SO_KEEPALIVE`, `SO_RCVBUF`, `SO_SNDBUF`,
   `TCP_NODELAY`, `SO_LINGER`, `SO_SNDTIMEO`, and finally `SO_RCVTIMEO`.
   `SO_RCVTIMEO` is last so the serial-console "last attempted" line pins the
   exact crashing option.

2. **`run_accept`** — binds a listen socket on `127.0.0.1:0`, spawns a
   `pthread` connector, `accept()`s the connection, then calls `setsockopt()`
   on the server-side accepted fd — mirroring the exact path taken by
   ClickHouse's `TCPHandler` thread.

Before every `setsockopt` call the `STEP()` macro flushes stderr, so the guest
serial log shows the last operation attempted before the kernel dies.

---

## Filing the bug upstream

Report to: https://github.com/smol-machines/smolvm

Attach:
- This reproducer
- The kernel oops from `agent-console.log`
- The smolvm version (`smolvm version`) and guest kernel version
  (`smolvm machine exec --name <vm> -- uname -r`)
