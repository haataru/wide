# SSTable benchmark

Build a Release binary on Linux:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DWIDE_BUILD_BENCHMARKS=ON
cmake --build build --parallel
for i in 1 2 3 4 5; do ./build/wide_bench 1000000 128 100000; done
```

Arguments: number of rows, bytes per value, number of point lookups. The
default is 100,000 rows, 128-byte values, and 10,000 lookups. Fixed-width
10-byte distinct keys and a fixed-seed lookup sequence make the workload
repeatable. It creates a unique temporary directory under the filesystem
selected by the OS (set TMPDIR to choose another) and removes only that
directory at exit. Run on a filesystem with enough free space and RAM.

## Measurements

- Durable write throughput includes all `add()` calls, pipelined writes
  and successful file `fsync`. Finish latency is one sample per run, so
  its within-run p50 and p99 are identical; use multiple runs to observe
  variance. Directory publication is not included.
- Sequential scan reads after the same table was written, through one
  cursor. It verifies key, value and timestamp in each record. Point reads
  then run one request at a time and verify every result.
- Logical MiB/s includes the key and value sizes, not serialized padding.
  `io_completions_per_second` counts harvested io_uring completions,
  including the write phase's fsync; these are **application IOPS, not
  physical device IOPS**.
- p50/p99 are nearest-rank callback latency for scan and point operations.
  Phase elapsed time additionally includes result verification and bookkeeping.
  Process peak RSS is Linux `getrusage(RUSAGE_SELF).ru_maxrss`, cumulative
  across phases; it includes builder memory, latency samples and process
  overhead and is not isolated per operation.

## Recorded baseline

Five fresh processes, Linux WSL2 6.18.33.2 on Ubuntu 26.04, GCC 15.2.0
Release (-O3), Intel Core i7-14700KF, 28 presented CPUs, 15 GiB visible RAM,
ext4 WSL virtual disk, `/tmp`. One event-loop caller thread; normal
SQPOLL preference and fallback. SSTable files use buffered I/O; no cache
flushes or CPU pinning. This is a local **warm/cache-inclusive** benchmark,
not a physical NVMe performance test.

1,000,000 rows, 128-byte values, table size 158,388,224 bytes, 100,000
point reads per run. Medians across five runs:

| Phase | Rows/s | Logical MiB/s | Application IOPS | p50 latency | p99 latency |
|---|---:|---:|---:|---:|---:|
| Durable build + finish | 3,881,110 | 510.78 | 149,283 | 141.23 ms (finish sample) | n/a |
| Warm scan | 8,409,240 | 1,106.71 | 323,436 | 0.040 µs | 0.824 µs |
| Warm point lookup | 859,594 | 113.13 | 859,594 | 1.060 µs | 2.969 µs |

Write throughput across runs ranged from 433.69 to 528.63 logical MiB/s;
finish latency from 136.69 to 159.19 ms. Scan throughput ranged from
1,054.86 to 1,156.46 logical MiB/s. Process peak RSS was about 308 MiB
(315,192 KiB median); this includes the in-memory builder. The five
raw result sets are in [wsl2-gcc15.csv](results/wsl2-gcc15.csv).

These figures describe this workload and environment only. They are not
a performance claim against other engines or proof of media durability.
A small benchmark correctness smoke test runs in CI when built with
`WIDE_BUILD_BENCHMARKS=ON`.
