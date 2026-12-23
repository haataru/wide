# 01. IO Framework Architecture

This document describes the lowest layer of the SDK: the completely asynchronous, zero-copy I/O subsystem.

## Core Concepts

Two properties matter for storage callers:
1. **Asynchronous Execution via io_uring**: Reads, writes, file syncs and timers are submitted to the Linux kernel via shared memory ring buffers (Submission Queue).
2. **Direct I/O (O_DIRECT)**: When requested and supported, direct I/O bypasses the kernel page cache. Completion of a write alone, buffered or direct, does not imply persistence after power loss.

## Components

### 1. IoUringContext
A thin, RAII wrapper around the raw `liburing` structs. It manages the lifecycle of the ring buffers and provides the raw primitives to `get_sqe()` (get a submission queue entry), `peek_cqe()` (poll for completions), and `advance_cqe()` (acknowledge completions).

### 2. EventLoop
The beating heart of the system. It owns the `IoUringContext` and maintains an active event loop.
- **Callback Slots**: Provides an array of `IoCallback` slots. Every `io_uring` request is tagged with a unique `user_data` integer comprising a slot index and a generation counter.
- **CQE Harvesting**: The `run_once()` method polls the Completion Queue. For every completion, it decodes the `user_data`, retrieves the corresponding lambda callback from the slot array, and invokes it.
- **Timers**: Supports asynchronous timers via `io_uring_prep_timeout`.

### 3. IoBuffer
Because `O_DIRECT` strictly requires aligned memory, `std::vector` and `malloc` are insufficient. `IoBuffer` allocates memory aligned to 4096 bytes using `posix_memalign`. It manages the lifetime of these aligned byte arrays and ensures data is structurally sound before being submitted to the kernel.

### 4. AsyncFile
An RAII wrapper over a Linux file descriptor.
- Uses the caller’s open flags. Direct I/O is opt-in and open retries without it if needed.
- Provides `read()` and `write()` methods that accept byte spans; an `IoBuffer` supplies 4KB-aligned storage.
- Exposes an asynchronous file `fsync()`; callers must check its result.
- Submits the operation to the `EventLoop` and calls the user's callback upon kernel completion.
