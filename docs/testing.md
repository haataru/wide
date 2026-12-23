# Testing Wide

Run the normal CMake build followed by `ctest --test-dir build --output-on-failure`.
Use a Linux filesystem supporting io_uring. CI also runs the tests with
AddressSanitizer, UndefinedBehaviorSanitizer and leak detection.

The deterministic large-dataset suite constructs 12,000 sorted distinct
keys and binary values at nine different lengths (including zero-length
and maximum-size values). It verifies two separate reopens with 1,024
point lookups each, batched 32 at a time, and full coverage through four
independent cursors submitted concurrently to one event loop. Results
are checked byte-for-byte, including timestamps for scans.

The V1 data block size is fixed at 4 KiB, not a configurable tuning
parameter. Varying record lengths exercises different block packing and
boundary transitions without introducing incompatible on-disk formats.
Other tests pin the exact serialized bytes, verify old-format reads,
multi-page footers, empty ranges, seek behavior, write and sync failure
reporting, and cursor cancellation/lifetime.

These tests cover normal I/O and selected failure paths. They are not a
power-loss test or a proof of durability on every filesystem/device.
