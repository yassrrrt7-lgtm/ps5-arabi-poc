# PS5 Firmware 5.50 (`0x5500008`) — Confirmed Read-Only Offsets

All offsets below were confirmed directly from live read-only `kprobe_550.elf` output on PlayStation 5 Firmware **5.50** (`fw_ver = 0x5500008`).

## Kernel Bases & Globals

| Symbol | Formula / Offset |
|---|---|
| `DATA_BASE` | `TEXT_BASE + 0xc40000` |
| `TEXT_BASE` | `DATA_BASE - 0xc40000` |
| `ROOTVNODE` | `DATA_BASE + 0x6853510` |
| `kernel_pmap_store` | `DATA_BASE + 0x3394a88` |

## Struct Offsets

### `struct proc`
| Field | Offset |
|---|---|
| `p_ucred` | `0x40` |
| `p_fd` | `0x48` |
| `p_pid` | `0xbc` |
| `p_vmspace` | `0x200` |
| `p_title_id` | `0x470` |
| `p_content_id` | `0x4cb` |
| `p_sysent` | `0x9c0` |

### `struct filedesc` & `struct vmspace`
| Struct | Field | Offset |
|---|---|---|
| `struct filedesc` | `fd_rdir` | `0x10` |
| `struct filedesc` | `fd_jdir` | `0x18` |
| `struct vmspace` | `vm_pmap` | `0x2e0` |

## `sysentvec` & `sv_table`

- **`struct sysent` stride**: `0x30` (`sy_narg` at `+0x00`, `sy_call` at `+0x08`)
- Both `sv_table` pointers carry `kstuff` upper tag **`0xdeb7`** when `kstuff` is active (canonicalized via `raw | 0xffff000000000000ULL`).

| ABI | `sysentvec` | `sv_size` | Canonical `sv_table` | `kstuff` Tag |
|---|---|---|---|---|
| **Native SELF (PS5)** | `DATA_BASE + 0xe00be8` | `0x2d4` | `DATA_BASE + 0x1b2210` | `0xdeb7` |
| **PS4 SELF (PS4)** | `DATA_BASE + 0xe00d60` | `0x2a5` | `DATA_BASE + 0x1a9c60` | `0xdeb7` |

## Verified Syscall Entries (`sy_call` relative to `TEXT_BASE`)

| Syscall # | Name | Native SELF | PS4 SELF | Notes |
|---|---|---|---|---|
| `#5` | `SYS_open` | `TEXT_BASE + 0x2a1850` | `TEXT_BASE + 0x2a1850` | Verified |
| `#6` | `SYS_close` | `TEXT_BASE + 0x2a2028` | `TEXT_BASE + 0x2a2028` | Verified |
| `#188` | `SYS_stat` | `TEXT_BASE + 0x2a1bd8` | `TEXT_BASE + 0x2a1bd8` | Verified |
| `#493` | `SYS_fstatat` | `TEXT_BASE + 0x2a23e0` | `narg = 0` (unused) | Native only |
| `#499` | `SYS_openat` | `TEXT_BASE + 0x2a2708` | `TEXT_BASE + 0x2a2708` | Verified |

### Syscalls Read Dynamically from `sv_table`
- `#189` — `SYS_fstat`
- `#477` — `SYS_mmap`
