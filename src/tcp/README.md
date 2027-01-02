# Linux IPv4 loopback candidate

The `networking_loopback` target uses C++20 on Linux with GCC or Clang
and CMake 3.20 or newer. Top-level builds expose it automatically. It is
excluded from the default build unless a linked target needs it or installation
is enabled. `NetworkingLibrary::loopback` names the same target in source builds
and in the installed package.

## Using the source from a parent project

Embedded builds provide only CLIENT and SERVER by default. To opt in, set
the option before the first call that adds the library. This offline example
assumes an existing executable named `app` and a local checkout at the
revision you want to test.

```cmake
include(FetchContent)
set(NETWORKINGLIBRARY_ENABLE_LOOPBACK ON)
FetchContent_Declare(SERVER SOURCE_DIR "/absolute/path/to/NetworkingLibrary")
FetchContent_MakeAvailable(SERVER)
target_link_libraries(app PRIVATE networking_loopback)
```

The same option works before `add_subdirectory`. Linking the target supplies
the include directory and C++20 requirement. Embedded builds keep the root
test suite out of the parent even with `BUILD_TESTING=ON`. An explicit opt-in
on an unsupported platform fails at configure time.

## Testing a local installation

Use a clean, revision-specific prefix for each Linux candidate. From the
repository root, build and install the static loopback library and its public
header with the standalone opt-in.

```sh
prefix="$PWD/build/$(git rev-parse HEAD)/prefix"
cmake -S . -B build/package -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DNETWORKINGLIBRARY_INSTALL_LOOPBACK=ON
cmake --build build/package
cmake --install build/package --prefix "$prefix"
```

Configure a separate CMake project with `-DCMAKE_PREFIX_PATH="$prefix"`.
After defining its executable, link the imported target to get the header
path and C++20 requirement.

```cmake
find_package(NetworkingLibrary CONFIG REQUIRED)
target_link_libraries(app PRIVATE NetworkingLibrary::loopback)
```

Run `ctest --test-dir build -L consumer --no-tests=error -V` in a test-enabled
root build. Alongside the two FetchContent cases, `installed_loopback` moves
a fresh install, restricts package discovery to its new prefix and builds a
C++17 consumer that relies on the target to select C++20. It checks
`00 ff 41` in both directions on 127.0.0.1 under one three-second deadline.

This experimental package has no release version or ABI guarantee. It omits
CLIENT, SERVER and HTTP adapters. For rollback, rebuild the source integration
at `e11d6c4b58aa7e4900fe895f66e5cd5ee415a513` with the FetchContent example
above. That revision has no install rules.

## Connection ownership

Include `tcp/loopback.h` and use `Networking::tcp`. Listen on 127.0.0.1 with
`Listener::listen()` for an ephemeral port, then pass the owner's `port()` to
`Socket::connect`. A fixed listener port may be 0 through 65535. Connect requires
1 through 65535. A successful listen, connect or accept returns a move-only owner
and `Status::complete`. Other outcomes return a closed owner. Closing a listener
leaves accepted sockets open. Moving transfers sole ownership, and closing twice
is safe. Serialize all operations, moves and closes for each owner.

## Byte results

Supply a byte span and a single absolute steady-clock deadline. The caller owns
storage and chooses the message size. No operation adds a terminator or resizes
storage. Only the first `bytes` of a receive span hold newly received data.

| Result | Meaning |
| --- | --- |
| complete | An empty span or the whole send_all or receive_exact span transferred |
| progress | send_some or receive_some transferred a positive count, possibly the whole span |
| eof | An orderly peer close ended a receive |
| timeout | The deadline was reached |
| cancelled | The supplied stop token requested cancellation |
| error | The error field holds the native errno or EIO for a zero-length result on a nonempty send |

Each result includes all bytes committed by this operation. EOF, failure, timeout
and cancellation leave the descriptor owned by the caller. Its peer may have
disconnected. A partial send cannot be rolled back. The caller decides whether
to resume at the returned offset or close.

Empty spans complete first. For nonempty transfers, invalid ownership precedes
stop, then expiry, then the next nonblocking attempt. A completed attempt wins
over a later stop. Sleeps in ppoll are capped at 10 ms and the remaining time.
Scheduling may delay wakeup. The [status policy](../../characterization/status-policy-v1/POLICY.md)
describes how retries preserve progress.

## Comparison

Run a top-level Debug or Release build with BUILD_TESTING enabled, then
`ctest --test-dir build --no-tests=error -V`. `native_loopback_contract` repeats 100 times
under a CTest watchdog. It checks both directions, real transfers larger than
socket buffers, forced short calls and interruption, terminal outcomes and
descriptor cleanup. Linker wrappers limit real transfers or inject specific
errors. The large transfers run without injected faults.

Run `ctest --test-dir build -R native_loopback_setup --no-tests=error -V`
to check listener setup failures. In each of 100 rounds, linker wrappers fail
SO_REUSEADDR, bind, listen and getsockname separately. Earlier calls use real
loopback sockets. Cleanup must close the socket exactly once before returning
a closed owner with port zero and the original error, even when close changes
errno. After each failure a new listener reuses that descriptor, exchanges
binary data both ways and returns the process descriptor count to baseline.
The test has a 30-second watchdog.

Run `ctest --test-dir build -R native_loopback_connect --no-tests=error -V`
for 100 rounds of client setup failures under a 30-second watchdog. The test
injects an immediate `connect` error, a `ppoll` failure after real readiness,
a failed `getsockopt` call and a successful query with a nonzero `SO_ERROR`.
In the last case the pending socket error takes precedence over `errno`.
Each failed attempt must preserve its error and close the client exactly once
before returning a closed owner. For the three failures after a real handshake,
the server must observe EOF. A new client then reuses the descriptor on the
same listener, exchanges binary data both ways and observes EOF. Each case
checks that the descriptor count returns to baseline.

Run `ctest --test-dir build -R native_loopback_accept --no-tests=error -V`
to check recovery with a real client and binary request already queued.
The test injects EMFILE or EINTR at `accept4`. Two more cases force EAGAIN
at `accept4` and inject ENOMEM or EINTR after `ppoll` observes read readiness.
EINTR must retry within the original call. EMFILE and ENOMEM must return
the original error and a closed socket without consuming the connection.
The caller retries on the same listener with the original deadline. All four
cases require the queued bytes, a binary reply and EOF. The test checks for
descriptor growth after each of 100 rounds under a 30-second watchdog.

Run `ctest --test-dir build -R native_loopback_readable_stop --no-tests=error -V`
to check cancellation between read readiness and the next receive attempt.
After the reader consumes `00 ff 41` and an idle poll confirms it is waiting,
the peer sends `42 00 fe`. A test wrapper requests stop when the real
`ppoll` reports readable data. The six-byte `receive_exact` must return
three bytes and `cancelled`, leaving the remaining storage untouched.
A retry at the returned offset on the same socket must read the exact
suffix followed by EOF. The test checks cleanup after each of 100 exchanges
per direction under a 30-second watchdog.

Run `ctest --test-dir build -R native_loopback_writable_stop --no-tests=error -V`
to check cancellation when a stalled socket becomes writable. The reader
waits for an idle write poll before draining the stream. On the next real
POLLOUT wake the wrapper requests stop. Within 100 ms, `send_all` must return
`cancelled` without another send attempt. Its count must match the bytes
accepted locally. The sender retries only the remaining span on the same
socket. The peer must receive exactly 4 MiB plus one byte of binary data
followed by EOF. Each exchange shares one three-second I/O deadline.
The test checks cleanup after 100 exchanges per direction under a 90-second
watchdog.

Run `ctest --test-dir build -R native_loopback_half_close --no-tests=error -V`
to check that EOF ends only the incoming stream. The fixture sends 1,024
bytes covering all byte values and calls Linux `shutdown(SHUT_WR)` on the
sending descriptor. This simulates a peer half-close without exposing a
native handle in the API. A 1,025-byte `receive_exact` returns the full
prefix and EOF, leaving the last byte untouched. Further reads return EOF.
Another send on the shut-down side returns zero bytes and EPIPE. The other
side can still send a binary reply, which must arrive intact before EOF.
Each exchange uses one three-second I/O deadline. The test checks cleanup
after 100 connections per direction under a 30-second watchdog.

Run `ctest --test-dir build -R native_loopback_reset --no-tests=error -V`
to check a real Linux TCP reset after a partial receive. The sender queues
`00 ff 41` and waits for the reader to observe an idle read poll while
requesting four bytes. The sender then closes with zero-time SO_LINGER.
`receive_exact` must report three bytes and ECONNRESET, preserve the prefix
and leave the fourth byte untouched. The receiver still owns its socket.
A subsequent send must return EPIPE with zero bytes. The test runs 100 times
in each direction under a 30-second watchdog and checks descriptor cleanup
after every connection.

Run `ctest --test-dir build -R native_loopback_send_reset --no-tests=error -V`
to check the sender when a peer resets a stalled transfer. The peer reads
257 bytes, checks their binary contents and closes with zero-time SO_LINGER
once an idle write poll confirms backpressure. The byte count on ECONNRESET
must equal the sum of positive Linux `send` results. These bytes entered the
local socket buffer. Delivery to the peer is not guaranteed. The sender
retains its socket and the next send must return zero bytes and EPIPE.
The test checks descriptor cleanup after each of 100 resets per direction
under a 30-second watchdog.

Run `ctest --test-dir build -R native_loopback_waits --no-tests=error -V` for
ten rounds of in-flight cancellation and timeout on accept, connect, receive
and send. A full Linux accept queue keeps connect pending. A peer that stops
reading creates send backpressure. Each case must observe a real idle
`ppoll` before returning. For cancellation a second thread requests stop
after that observation, leaving all socket operations on the calling thread.
The test allows 100 ms from the stop request or absolute deadline, with a
30-second CTest watchdog. It checks the received prefix, drains the reported
send count through EOF, and verifies descriptor cleanup after each group.

Run `ctest --test-dir build -R native_loopback_resume --no-tests=error -V`
to check resumption on the same connection after timeout or cancellation.
For each operation, retry only `span.subspan(result.bytes)` with a new
deadline and a token that has not been stopped. The count is relative to
the span passed to that call. A send count includes bytes queued locally
that the peer may still need to read.

In each trial a receive stops after 513 bytes. Sending the remaining data
then stalls under backpressure. Both peers resume from their own offsets
under one new three-second deadline. The test requires the exact 4 MiB
plus one byte, immediate EOF on the next read after client close, and no
descriptor growth. It runs ten trials per outcome under a 90-second watchdog.

Run `ctest --test-dir build -R native_loopback_restart --no-tests=error -V`
to exercise serialized listener restart on Linux. Cancel a waiting accept and
wait for it to return before closing the listener. Existing connections retain
their owners. Both the original and replacement listeners set SO_REUSEADDR
before binding. The test reopens the same loopback port with an accepted
connection still active and again after server-initiated closes and peer EOF.
It checks binary requests and responses on all three connections, verifies
that a closed listener cannot accept or close through a reused descriptor,
and checks cleanup after each of 100 rounds under a 30-second watchdog.
This test covers replacement of this library's loopback listeners only.

## Handoff from the legacy Linux server

Run `ctest --test-dir build -R legacy_to_native_handoff --no-tests=error -V`
for 100 paired trials under a 30-second watchdog. The legacy `Server` binds
127.0.0.1 without SO_REUSEADDR. After `Shutdown()` closes its listener, a
live accepted connection still blocks the candidate from binding the port.
`Listener::listen(port)` must return `Status::error`, EADDRINUSE and a closed
owner. The legacy connection must still deliver a NUL byte.

| Close order after the failed bind | Immediate retry on the same port |
| --- | --- |
| Client closes, legacy server reads EOF and disconnects | Success. A new client and the candidate exchange binary requests and responses and observe orderly EOF. |
| Legacy server disconnects, client reads EOF and closes | EADDRINUSE, even with no application socket left open. |

The test checks each socket close and the process descriptor count in both
cases. A server-side active close can leave the port in TIME_WAIT.

### Bounded restart after a server-first close

Use `Listener::listen_until(port, deadline, stop_token)` to wait for a fixed
loopback port (1 through 65535). The one-shot `listen` still returns immediately
on a conflict and supports port zero. A busy port may belong to another process.
Waiting does not reserve the port or guarantee a restart.

The first attempt is immediate. Only EADDRINUSE triggers retries. Each failed
socket closes before the wait. Attempts are spaced at least 100 ms apart to
limit socket churn. The wait checks for cancellation at most every 10 ms,
subject to scheduling. Invalid port takes precedence over cancellation, then
expiry of the original steady-clock deadline. A successful attempt returns
the listener even if stop arrives during that attempt. Timeout, cancellation
and other errors return closed owners. Only errors carry an errno.

Run `ctest --test-dir build -R legacy_to_native_recovery --no-tests=error -V`
for a real server-first close. The test checks invalid input, pre-requested
stop, expiry, injected socket exhaustion, timeout across retries and stop
during a wait. It then allows 90 seconds for Linux to release the original
port and verifies the binary exchange and EOF on that port. This test can
take about a minute. Its 105-second watchdog is independent of the operation
deadline. Neither bound specifies a portable TIME_WAIT duration.

The [legacy driver](../../characterization/contract-baseline-v1/run.py) independently
checks that embedded NUL, all byte values, fragmented reads, short writes and
negative receive handling still fail its proposed contract. All five must pass
on the new path. Legacy implementation details such as process exit during a
bind retry are outside the replacement contract.

This slice covers serialized Linux loopback only. Concurrent shutdown, Windows,
packaging and http-server integration still require separate qualification.
