# Wide

[![C++](https://img.shields.io/badge/C%2B%2B-23-blue.svg?logo=cplusplus)](https://isocpp.org)
[![License](https://img.shields.io/badge/license-GPLv3-green.svg)](https://www.gnu.org/licenses/gpl-3.0)
[![CI](https://github.com/haataru/wide/actions/workflows/ci.yml/badge.svg)](https://github.com/haataru/wide/actions/workflows/ci.yml)

An immutable SSTable storage SDK for C++23. Wide provides asynchronous
pipelined file writes, point lookup through a block index and Bloom filter,
and forward range scans with a single data-block buffer per cursor.

Wide is a storage component, not a database: it has no WAL, MemTable,
compaction or query planner. It uses Linux io_uring and buffered SSTable
I/O. The underlying file wrapper can opt in to direct I/O. Successful
builder finalization requires full writes followed by file fsync; atomic
publication is the caller's responsibility.

## Build and test

Requires Linux with io_uring, GCC 13+ with C++23 support, CMake 3.25+,
pkg-config and liburing development headers/library.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Install and consume

```sh
cmake -S . -B build-sdk -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-sdk --parallel
cmake --install build-sdk --prefix "$HOME/.local"
```

In a downstream CMake project:

```cmake
find_package(Wide 1 CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE Wide::core)
```

See the [SDK interface and installation guide](docs/api.md) and
[external consumer example](examples/consumer) for details.

## Documentation

- [I/O framework](docs/framework.md)
- [Storage engine](docs/storage_engine.md)
- [SSTable V1 file format and finish guarantees](docs/sstable-format.md)
- [Sequential reads and range scans](docs/range-scan.md)
- [Testing and normal failure coverage](docs/testing.md)
- [Reproducible SSTable benchmark](benchmarks/README.md)
