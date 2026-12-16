# fing

A ping clone written in FC, demonstrating network programming with the `std::net` stdlib module.

**Linux only.** fing uses ICMP raw sockets, `gettimeofday`, and `SO_RCVTIMEO` with a `timeval` struct — none of which directly map to Windows. The Windows ICMP API is `IcmpSendEcho` from `<icmpapi.h>` (a different programming model), and `SO_RCVTIMEO` on Winsock takes a `DWORD` of milliseconds rather than a `timeval`. On Windows, `run.sh` still builds and runs the binary, but it just prints a message and exits.

## Usage

```
./demos/fing/run.sh <host>
```

The first run will prompt for `sudo` to set `cap_net_raw` on the binary (same capability `/usr/bin/ping` uses for raw ICMP sockets). After that, subsequent rebuilds will re-prompt since the binary is recompiled.

Examples:

```
./demos/fing/run.sh google.com
./demos/fing/run.sh 8.8.8.8
```

Output:

```
FING google.com (142.250.217.142)
64 bytes from 142.250.217.142: icmp_seq=0 ttl=118 time=17.3 ms
64 bytes from 142.250.217.142: icmp_seq=1 ttl=118 time=18.1 ms
64 bytes from 142.250.217.142: icmp_seq=2 ttl=118 time=16.9 ms
64 bytes from 142.250.217.142: icmp_seq=3 ttl=118 time=17.0 ms

--- google.com fing statistics ---
4 packets transmitted, 4 received, 0% packet loss
rtt min/avg/max = 16.9/17.3/18.1 ms
```

## FC features demonstrated

- **C interop via `extern`**: Binds what `std::net` leaves out, `setsockopt` (`sys/socket.h`) and `gettimeofday` (`sys/time.h`), using `extern` functions, structs, and constants.
- **Extern constants with `as` aliasing**: `extern SO_RCVTIMEO as so_rcvtimeo: i32` pulls a C macro's value from its header with FC-style naming.
- **Extern structs**: `struct timeval` is declared as an extern struct and used directly, for the clock and for the receive timeout.
- **Pointer casts**: `setsockopt` takes its option value as `(const any*) &timeout`.
- **Result types for error handling**: `net.resolve` returns `u32!` and `net.open_icmp` returns `i32!`, checked with `.is_err` and unwrapped with `!`. A receive is matched, with the timeout as the named error `net.conn.would_block`.
- **Bitwise operations**: ICMP checksum computed in pure FC using `<<`, `>>`, `|`, `&`, `~` on `u16`/`u32`.
- **Raw byte buffer manipulation**: ICMP packets constructed by writing individual bytes into `u8[]` slices via `.ptr[i]` indexing.
- **String interpolation**: `io.write` with `%d{expr}` and `%s{expr}` for formatted output.
- **Stdlib modules**: Uses `std::net` (sockets, DNS, byte order, address construction), `std::sys` (PID, sleep, exit), and `std::io` (file handle output).
