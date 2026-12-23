# Wide 1.0 SDK interface

Wide provides immutable SSTable writing, point lookup and forward range
scans. It does not provide a database, transaction manager, WAL, compaction
or mutable table layer.

## Installation and linking

On Linux with a kernel permitting io_uring, install GCC with C++23 support
(GCC 13+), CMake 3.25+, pkg-config and liburing development headers and
library. The build obtains xxHash and, if tests are enabled, GoogleTest.
To install the standalone static library:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build --parallel
cmake --install build --prefix "$HOME/.local"
cmake -S examples/consumer -B build-consumer -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build-consumer
./build-consumer/wide_example
```

Downstream CMake projects need only:

```cmake
find_package(Wide 1 CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE Wide::core)
```

Use `#include <storage/sstable.h>` and the `widedb::storage` namespace.
The exported target carries the public C++23 requirement, headers and
liburing dependency. The installed library does not need GoogleTest,
spdlog or Google Benchmark. The CMake package is relocatable; applications
must provide a compatible liburing installation. See the working
[external consumer](../examples/consumer).

## Supported surface

- `widedb::io::EventLoop`: construct once per owning thread; progress
  I/O with `run_once()` or `run()/stop()`. Keep the loop alive until all
  callbacks have completed.
- `SstableBuilder`: open a new destination, add distinct lexicographically
  ascending raw byte keys and their values, then call `finish()` once.
  `add()` copies input. The completion owns its write batch, even if the
  builder has been destroyed. A successful callback means complete writes
  and a successful file sync, subject to the filesystem/device contract;
  it does not mean atomic replacement or a synced directory entry.
- `SstableReader`: create under `std::shared_ptr`, call `init()` once,
  then read immutable published files. Retain the reader until point
  requests complete. `get()` returns an owned byte vector or empty
  optional; the legacy signature does not distinguish an absent key from
  a read failure. Check initialization separately.
- `SstableCursor`: use `scan()` to create a cursor, with optional
  inclusive lower and exclusive upper bounds. `next()` reports an owned
  record, EOF or error; one pending request per cursor. It is forward-only
  and supports cancellation. See the [scan contract](range-scan.md).
- `Slice`, `Timestamp`, `StorageError`, and the callback/result aliases
  exposed by those APIs.

Async callbacks may be invoked inline. Use one thread per event-loop
instance and keep all objects associated with that loop on its owning
thread; independent requests and cursors can overlap in flight. Data
files are immutable after successful finalization; the supported use
case is local, complete files produced by the writer or compatible
legacy files. The [V1 format](sstable-format.md) documents exact byte
layout and limits.

The 1.x package version promises source-level API compatibility for the
supported surface; it does not establish a stable C++ binary ABI across
compiler or standard library versions. Rebuild consumers against their
toolchain. The other installed headers supply implementation types and
dependencies and should not be treated as an API stability promise.
